#include "../../vendor/cjson/cJSON.h"
#include "../../vendor/yaml/yaml.h"
#include "io.h"
#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef DM_TEST
int dm_test_offline; // a test sets this: any request that is not cached fails with DM_ENOTSUP
#endif

// #region arena

typedef struct arena {
	void** p;
	size_t n, cap;
} arena;

static void* arena_alloc(arena* a, size_t n) {
	if (a->n == a->cap) {
		size_t cap = a->cap ? a->cap * 2 : 64;
		void** p = realloc(a->p, cap * sizeof *p);
		if (!p) return NULL;
		a->p = p, a->cap = cap;
	}
	void* m = calloc(1, n ? n : 1);
	if (m) a->p[a->n++] = m;
	return m;
}

static char* arena_strdup(arena* a, const char* s, size_t len) {
	char* d = arena_alloc(a, len + 1);
	if (d) memcpy(d, s, len), d[len] = 0;
	return d;
}

static void arena_free(arena* a) {
	for (size_t i = 0; i < a->n; i++) free(a->p[i]);
	free(a->p);
	a->p = NULL, a->n = a->cap = 0;
}

// #endregion

// #region corpus parse

typedef struct ynode {
	int type; // 0 scalar, 1 sequence, 2 mapping
	int line;
	char* val;                         // scalar text
	char* key;                         // mapping pair key
	struct ynode* value;               // mapping pair value
	struct ynode *first, *last, *next; // children; a pair or sequence item is a sibling chain
} ynode;

#define Y_SCALAR 0
#define Y_SEQ 1
#define Y_MAP 2

static int ev_next(yaml_parser_t* p, yaml_event_t* e, const char* path, dm_error* err) {
	if (yaml_parser_parse(p, e)) return DM_OK;
	return dm_err_set(
		err, DM_EINVAL, "%s:%d: %s", path, (int) p->problem_mark.line + 1,
		p->problem ? p->problem : "yaml error"
	);
}

static void y_append(ynode* parent, ynode* child) {
	if (parent->last)
		parent->last->next = child;
	else
		parent->first = child;
	parent->last = child;
}

// consumes and deletes ev
static ynode* node_from(
	yaml_parser_t* p, yaml_event_t* ev, arena* a, const char* path, dm_error* err
) {
	ynode* n = arena_alloc(a, sizeof *n);
	if (!n) {
		yaml_event_delete(ev);
		dm_err_set(err, DM_ENOMEM, "out of memory");
		return NULL;
	}
	n->line = (int) ev->start_mark.line + 1;
	if (ev->type == YAML_SCALAR_EVENT) {
		n->type = Y_SCALAR;
		n->val = arena_strdup(a, (const char*) ev->data.scalar.value, ev->data.scalar.length);
		yaml_event_delete(ev);
		return n;
	}
	if (ev->type != YAML_SEQUENCE_START_EVENT && ev->type != YAML_MAPPING_START_EVENT) {
		yaml_event_delete(ev);
		dm_err_set(err, DM_EINVAL, "%s:%d: unexpected yaml event", path, n->line);
		return NULL;
	}
	int is_map = ev->type == YAML_MAPPING_START_EVENT;
	n->type = is_map ? Y_MAP : Y_SEQ;
	yaml_event_delete(ev);
	for (;;) {
		yaml_event_t e;
		if (ev_next(p, &e, path, err)) return NULL;
		int end = is_map ? e.type == YAML_MAPPING_END_EVENT : e.type == YAML_SEQUENCE_END_EVENT;
		if (end) {
			yaml_event_delete(&e);
			return n;
		}
		if (!is_map) {
			ynode* item = node_from(p, &e, a, path, err);
			if (!item) return NULL;
			y_append(n, item);
			continue;
		}
		if (e.type != YAML_SCALAR_EVENT) {
			yaml_event_delete(&e);
			dm_err_set(err, DM_EINVAL, "%s:%d: mapping key must be a scalar", path, n->line);
			return NULL;
		}
		ynode* pair = arena_alloc(a, sizeof *pair);
		if (!pair) {
			yaml_event_delete(&e);
			dm_err_set(err, DM_ENOMEM, "out of memory");
			return NULL;
		}
		pair->type = Y_SCALAR;
		pair->line = (int) e.start_mark.line + 1;
		pair->key = arena_strdup(a, (const char*) e.data.scalar.value, e.data.scalar.length);
		yaml_event_delete(&e);
		if (ev_next(p, &e, path, err)) return NULL;
		pair->value = node_from(p, &e, a, path, err);
		if (!pair->value) return NULL;
		y_append(n, pair);
	}
}

static const ynode* map_get(const ynode* m, const char* key) {
	for (const ynode* c = m->first; c; c = c->next)
		if (!strcmp(c->key, key)) return c->value;
	return NULL;
}

static int in_list(const char* list, const char* word) {
	size_t wl = strlen(word);
	for (const char* s = list; *s;) {
		while (*s == ' ') s++;
		const char* e = s;
		while (*e && *e != ' ') e++;
		if ((size_t) (e - s) == wl && !memcmp(s, word, wl)) return 1;
		s = e;
	}
	return 0;
}

static int parse_int(const char* s, long long* out) {
	char* end;
	errno = 0;
	long long v = strtoll(s, &end, 10);
	if (errno || end == s || *end) return -1;
	*out = v;
	return 0;
}

static const struct kind_spec {
	const char *kind, *required, *allowed;
} kind_specs[] = {
	{"url-list", "file", "file"},
	{"url-template", "template vars", "template vars"},
	{"archive", "url", "url"},
	{"local", "path", "path"},
	{"npm", "package versions mode", "package versions mode scan_js"},
	{"npm-search", "queries", "queries max versions mode scan_js"},
	{"github-releases", "file", "file"},
	{"pyodide", "", "package"},
	{"conda", "channel subdir", "channel subdir"},
	{"wasmer", "", "versions skip_namespaces"},
};

static const char* domains[] = {"images",       "runtimes",  "databases",   "compression",
								"crypto",       "numeric",   "documents",   "games",
								"os-emulators", "text",      "audio-video", "networking",
								"ml",           "dev-tools", "web-apps",    "mixed"};

static const char common_keys[] = "id kind domain tier expect license notes lineage";
// every kind accepts these; the resolver reads them through kv_get
static const char universal_keys[] = "max_bytes limit";

// a value is one line of kv text per list item; map entries are "k=v" lines
static char* flatten(arena* a, const ynode* v, const char* key, const char* path, dm_error* err) {
	dm_buf b = {0};
	if (v->type == Y_SCALAR) {
		dm_buf_put(&b, v->val, strlen(v->val));
	}
	else if (v->type == Y_SEQ) {
		for (const ynode* c = v->first; c; c = c->next) {
			if (c->type != Y_SCALAR) goto bad;
			if (b.n) dm_buf_put(&b, "\n", 1);
			dm_buf_put(&b, c->val, strlen(c->val));
		}
	}
	else {
		for (const ynode* pair = v->first; pair; pair = pair->next) {
			const ynode* x = pair->value;
			if (x->type == Y_SCALAR) {
				dm_buf_printf(&b, "%s=%s\n", pair->key, x->val);
				continue;
			}
			if (x->type != Y_SEQ) goto bad;
			for (const ynode* c = x->first; c; c = c->next) {
				if (c->type != Y_SCALAR) goto bad;
				dm_buf_printf(&b, "%s=%s\n", pair->key, c->val);
			}
		}
	}
	char* out = arena_strdup(a, (const char*) (b.p ? b.p : (const uint8_t*) ""), b.n);
	dm_buf_free(&b);
	if (!out) dm_err_set(err, DM_ENOMEM, "out of memory");
	return out;
bad:
	dm_buf_free(&b);
	dm_err_set(err, DM_EINVAL, "%s:%d: '%s' has the wrong shape", path, v->line, key);
	return NULL;
}

static int valid_id(const char* s) {
	size_t n = strlen(s);
	if (!n || n > 95 || !((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= '0' && s[0] <= '9'))) return 0;
	for (size_t i = 0; i < n; i++)
		if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '-'))
			return 0;
	return 1;
}

static int valid_versions(const char* v) {
	long long n;
	if (!strcmp(v, "all") || !strcmp(v, "latest")) return 1;
	return !strncmp(v, "last:", 5) && !parse_int(v + 5, &n) && n >= 1 && n <= 10000;
}

static int parse_source(
	const ynode* m, dm_source* s, arena* a, const char* path, long long deftier, dm_error* err
) {
	const ynode* kind = map_get(m, "kind");
	const char* kname = kind && kind->type == Y_SCALAR ? kind->val : NULL;
	const struct kind_spec* ks = NULL;
	if (kname)
		for (size_t i = 0; i < sizeof kind_specs / sizeof *kind_specs; i++)
			if (!strcmp(kind_specs[i].kind, kname)) ks = &kind_specs[i];
	if (!ks)
		return dm_err_set(
			err, DM_EINVAL, "%s:%d: unknown kind '%s'", path, m->line, kname ? kname : "(none)"
		);

	for (const ynode* c = m->first; c; c = c->next)
		if (!in_list(common_keys, c->key) && !in_list(ks->allowed, c->key) &&
			!in_list(universal_keys, c->key))
			return dm_err_set(
				err, DM_EINVAL, "%s:%d: unknown key '%s' for kind '%s'", path, c->line, c->key,
				ks->kind
			);
	for (const char* r = ks->required; *r;) {
		char word[64];
		size_t w = 0;
		while (*r && *r != ' ') word[w++] = *r++;
		word[w] = 0;
		while (*r == ' ') r++;
		if (w && !map_get(m, word))
			return dm_err_set(
				err, DM_EINVAL, "%s:%d: kind '%s' needs '%s'", path, m->line, ks->kind, word
			);
	}

	const ynode* v = map_get(m, "id");
	if (!v || v->type != Y_SCALAR || !valid_id(v->val))
		return dm_err_set(err, DM_EINVAL, "%s:%d: 'id' must be lowercase [a-z0-9-]", path, m->line);
	snprintf(s->id, sizeof s->id, "%s", v->val);
	snprintf(s->kind, sizeof s->kind, "%s", kname);

	v = map_get(m, "domain");
	int ok = 0;
	if (v && v->type == Y_SCALAR)
		for (size_t i = 0; i < sizeof domains / sizeof *domains; i++)
			if (!strcmp(v->val, domains[i])) ok = 1;
	if (!ok)
		return dm_err_set(
			err, DM_EINVAL, "%s:%d: 'domain' is missing or not a known domain", path, m->line
		);
	snprintf(s->domain, sizeof s->domain, "%s", v->val);

	s->tier = (int) deftier;
	if ((v = map_get(m, "tier"))) {
		long long t;
		if (v->type != Y_SCALAR || parse_int(v->val, &t) || t < 1 || t > 3)
			return dm_err_set(err, DM_EINVAL, "%s:%d: 'tier' must be 1, 2 or 3", path, v->line);
		s->tier = (int) t;
	}
	s->expect = -1;
	if ((v = map_get(m, "expect"))) {
		long long e;
		if (v->type != Y_SCALAR)
			return dm_err_set(err, DM_EINVAL, "%s:%d: 'expect' is a count", path, v->line);
		if (!strcmp(v->val, "unknown") || !strcmp(v->val, "null") || !strcmp(v->val, "~") ||
			!v->val[0])
			s->expect = -1;
		else if (parse_int(v->val, &e) || e < 0)
			return dm_err_set(
				err, DM_EINVAL, "%s:%d: 'expect' must be a count or unknown", path, v->line
			);
		else
			s->expect = e;
	}
	if ((v = map_get(m, "license")) && v->type == Y_SCALAR)
		snprintf(s->license, sizeof s->license, "%s", v->val);
	snprintf(s->lineage, sizeof s->lineage, "none");
	if ((v = map_get(m, "lineage"))) {
		if (v->type != Y_SCALAR ||
			(strcmp(v->val, "package") && strcmp(v->val, "repo") && strcmp(v->val, "none")))
			return dm_err_set(
				err, DM_EINVAL, "%s:%d: 'lineage' is package, repo or none", path, v->line
			);
		snprintf(s->lineage, sizeof s->lineage, "%s", v->val);
	}

	// per-kind value checks; every other key is stored as kv text for the resolver
	size_t nkv = 0;
	for (const ynode* c = m->first; c; c = c->next)
		if (!in_list(common_keys, c->key)) nkv++;
	s->kv = arena_alloc(a, nkv * sizeof *s->kv);
	if (!s->kv && nkv) return dm_err_set(err, DM_ENOMEM, "out of memory");
	s->nkv = 0;
	for (const ynode* c = m->first; c; c = c->next) {
		if (in_list(common_keys, c->key)) continue;
		const ynode* x = c->value;
		if (!strcmp(c->key, "versions") && (x->type != Y_SCALAR || !valid_versions(x->val)))
			return dm_err_set(
				err, DM_EINVAL, "%s:%d: 'versions' is all, latest or last:N", path, x->line
			);
		if (!strcmp(c->key, "mode") &&
			(x->type != Y_SCALAR || (strcmp(x->val, "wasm-files") && strcmp(x->val, "tarball"))))
			return dm_err_set(
				err, DM_EINVAL, "%s:%d: 'mode' is wasm-files or tarball", path, x->line
			);
		if (!strcmp(c->key, "scan_js") &&
			(x->type != Y_SCALAR || (strcmp(x->val, "true") && strcmp(x->val, "false"))))
			return dm_err_set(err, DM_EINVAL, "%s:%d: 'scan_js' is true or false", path, x->line);
		if (!strcmp(c->key, "max")) {
			long long mx;
			if (x->type != Y_SCALAR || parse_int(x->val, &mx) || mx < 1 || mx > 100000)
				return dm_err_set(err, DM_EINVAL, "%s:%d: 'max' is 1..100000", path, x->line);
		}
		if (!strcmp(c->key, "max_bytes")) {
			long long mb;
			if (x->type != Y_SCALAR || parse_int(x->val, &mb) || mb < 1)
				return dm_err_set(
					err, DM_EINVAL, "%s:%d: 'max_bytes' is a byte count", path, x->line
				);
		}
		if (!strcmp(c->key, "limit")) {
			long long lm;
			if (x->type != Y_SCALAR || parse_int(x->val, &lm) || lm < 1 || lm > 100000)
				return dm_err_set(err, DM_EINVAL, "%s:%d: 'limit' is 1..100000", path, x->line);
		}
		char* val = flatten(a, x, c->key, path, err);
		if (!val) return DM_EINVAL;
		dm_kv* kv = &s->kv[s->nkv++];
		kv->key = arena_strdup(a, c->key, strlen(c->key));
		kv->val = val;
	}
	return DM_OK;
}

int dm_corpus_parse(const char* yaml_path, dm_corpus** out, dm_error* err) {
	*out = NULL;
	FILE* f = fopen(yaml_path, "rb");
	if (!f) return dm_err_set(err, DM_EIO, "open %s: %s", yaml_path, strerror(errno));
	yaml_parser_t p;
	yaml_event_t e;
	memset(&e, 0, sizeof e);
	if (!yaml_parser_initialize(&p)) {
		fclose(f);
		return dm_err_set(err, DM_ENOMEM, "yaml parser init");
	}
	yaml_parser_set_input_file(&p, f);

	arena tree = {0};
	dm_corpus* c = calloc(1, sizeof *c);
	int rc = DM_OK;
	if (!c) {
		rc = dm_err_set(err, DM_ENOMEM, "out of memory");
		goto done;
	}
	arena* ka = calloc(1, sizeof *ka);
	if (!ka) {
		rc = dm_err_set(err, DM_ENOMEM, "out of memory");
		goto done;
	}
	c->arena = ka;
	c->max_bytes = 536870912;
	if ((rc = dm_sha256_file(yaml_path, c->sha256, NULL, err))) goto done;

	// document: skip to the root value
	ynode* root = NULL;
	for (;;) {
		if ((rc = ev_next(&p, &e, yaml_path, err))) goto done;
		if (e.type == YAML_DOCUMENT_START_EVENT) {
			yaml_event_delete(&e);
			if ((rc = ev_next(&p, &e, yaml_path, err))) goto done;
			root = node_from(&p, &e, &tree, yaml_path, err);
			if (!root) {
				rc = DM_EINVAL;
				goto done;
			}
			break;
		}
		if (e.type == YAML_STREAM_END_EVENT) {
			yaml_event_delete(&e);
			rc = dm_err_set(err, DM_EINVAL, "%s: empty corpus", yaml_path);
			goto done;
		}
		yaml_event_delete(&e);
	}
	if (root->type != Y_MAP) {
		rc = dm_err_set(
			err, DM_EINVAL, "%s:%d: corpus root must be a mapping", yaml_path, root->line
		);
		goto done;
	}

	long long defmax = 536870912, deftier = 1;
	const ynode* v;
	for (const ynode* k = root->first; k; k = k->next) {
		if (strcmp(k->key, "corpus") && strcmp(k->key, "version") && strcmp(k->key, "defaults") &&
			strcmp(k->key, "sources")) {
			rc = dm_err_set(
				err, DM_EINVAL, "%s:%d: unknown top-level key '%s'", yaml_path, k->line, k->key
			);
			goto done;
		}
	}
	if (!(v = map_get(root, "corpus")) || v->type != Y_SCALAR || !valid_id(v->val)) {
		rc = dm_err_set(err, DM_EINVAL, "%s: 'corpus' id is missing", yaml_path);
		goto done;
	}
	snprintf(c->id, sizeof c->id, "%s", v->val);
	if (!(v = map_get(root, "version")) || v->type != Y_SCALAR || strcmp(v->val, "1")) {
		rc = dm_err_set(err, DM_EINVAL, "%s: 'version' must be 1", yaml_path);
		goto done;
	}
	c->version = 1;
	if ((v = map_get(root, "defaults"))) {
		if (v->type != Y_MAP) {
			rc = dm_err_set(err, DM_EINVAL, "%s:%d: 'defaults' is a mapping", yaml_path, v->line);
			goto done;
		}
		for (const ynode* k = v->first; k; k = k->next) {
			long long n;
			if (!strcmp(k->key, "max_bytes") && k->value->type == Y_SCALAR &&
				!parse_int(k->value->val, &n) && n > 0)
				defmax = n;
			else if (
				!strcmp(k->key, "tier") && k->value->type == Y_SCALAR &&
				!parse_int(k->value->val, &n) && n >= 1 && n <= 3
			)
				deftier = n;
			else {
				rc = dm_err_set(
					err, DM_EINVAL, "%s:%d: bad defaults key '%s'", yaml_path, k->line, k->key
				);
				goto done;
			}
		}
	}
	c->max_bytes = defmax;

	const ynode* srcs = map_get(root, "sources");
	if (!srcs || srcs->type != Y_SEQ) {
		rc = dm_err_set(err, DM_EINVAL, "%s: 'sources' is a list", yaml_path);
		goto done;
	}
	size_t nsrc = 0;
	for (const ynode* m = srcs->first; m; m = m->next) nsrc++;
	c->sources = calloc(nsrc ? nsrc : 1, sizeof *c->sources);
	if (!c->sources) {
		rc = dm_err_set(err, DM_ENOMEM, "out of memory");
		goto done;
	}
	char real[PATH_MAX];
	const char* abs = realpath(yaml_path, real) ? real : yaml_path;
	char* dir = arena_strdup(ka, abs, strlen(abs));
	char* slash = dir ? strrchr(dir, '/') : NULL;
	if (!dir) {
		rc = dm_err_set(err, DM_ENOMEM, "out of memory");
		goto done;
	}
	if (slash) *slash = 0;
	for (const ynode* m = srcs->first; m; m = m->next) {
		if (m->type != Y_MAP) {
			rc = dm_err_set(err, DM_EINVAL, "%s:%d: a source is a mapping", yaml_path, m->line);
			goto done;
		}
		dm_source* s = &c->sources[c->nsources];
		if ((rc = parse_source(m, s, ka, yaml_path, deftier, err))) goto done;
		for (size_t i = 0; i < c->nsources; i++)
			if (!strcmp(c->sources[i].id, s->id)) {
				rc = dm_err_set(
					err, DM_EINVAL, "%s:%d: duplicate source id '%s'", yaml_path, m->line, s->id
				);
				goto done;
			}
		snprintf(s->base_dir, sizeof s->base_dir, "%s", dir);
		c->nsources++;
	}
	*out = c;
	c = NULL;
	rc = DM_OK;
done:
	yaml_event_delete(&e);
	yaml_parser_delete(&p);
	fclose(f);
	arena_free(&tree);
	if (c) {
		if (c->arena) arena_free(c->arena), free(c->arena);
		free(c->sources);
		free(c);
	}
	return rc;
}

void dm_corpus_free(dm_corpus* c) {
	if (!c) return;
	if (c->arena) {
		arena_free(c->arena);
		free(c->arena);
	}
	free(c->sources);
	free(c);
}

// #endregion

// #region http

static double last_req;

static void rate_wait(void) {
	if (last_req > 0) {
		double gap = dm_mono() - last_req;
		if (gap < 0.2) {
			struct timespec ts = {0, (long) ((0.2 - gap) * 1e9)};
			nanosleep(&ts, NULL);
		}
	}
	last_req = dm_mono();
}

static void cache_name(
	char* out, size_t n, const char* dir, const char* variant, const char* url, const char* ext
) {
	char key[4200], hex[65];
	snprintf(key, sizeof key, "%s\n%s", variant, url);
	dm_sha256_hex(key, strlen(key), hex);
	snprintf(out, n, "%s/%s.%s", dir, hex, ext);
}

static int is_fresh(const char* path) {
	struct stat st;
	return !stat(path, &st) && dm_now() - (int64_t) st.st_mtime < 86400;
}

static long read_code(const char* path) {
	dm_buf b = {0};
	dm_error e;
	long code = 200;
	if (dm_read_file(path, &b, 64, &e) == DM_OK && b.p) {
		dm_buf_put(&b, "", 1);
		code = strtol((char*) b.p, NULL, 10);
	}
	dm_buf_free(&b);
	return code;
}

// the Retry-After header of the last response, in seconds; 0 when absent
static long retry_after(const char* hdr_path) {
	dm_buf b = {0};
	dm_error e;
	long secs = 0;
	if (dm_read_file(hdr_path, &b, 1 << 20, &e) == DM_OK && b.p) {
		dm_buf_put(&b, "", 1);
		const char* p = strcasestr((char*) b.p, "retry-after:");
		if (p) secs = strtol(p + 12, NULL, 10);
	}
	dm_buf_free(&b);
	return secs > 0 && secs < 3600 ? secs : 0;
}

// GET (or a JSON POST when `post` is set) through curl with cached responses; *status is the final
// HTTP code (200, 404, ...). `key` names the cache entry (the url when NULL). Retries 429, 5xx and
// network errors up to 5 times. The body is NUL-terminated (n excludes it).
static int http_req(
	const char* url, const char* post, const char* key, const char* variant, const char* dir,
	dm_buf* body, long* status, dm_error* err
) {
	const char* ck = key ? key : url;
	char bp[PATH_MAX], cp[PATH_MAX], tp[PATH_MAX], hp[PATH_MAX];
	cache_name(bp, sizeof bp, dir, variant, ck, "body");
	cache_name(cp, sizeof cp, dir, variant, ck, "code");
	cache_name(tp, sizeof tp, dir, variant, ck, "tmp");
	cache_name(hp, sizeof hp, dir, variant, ck, "hdr");

	if (is_fresh(bp)) {
		*status = read_code(cp);
		int rc = dm_read_file(bp, body, 0, err);
		if (rc) return rc;
		dm_buf_put(body, "", 1), body->n--;
		return DM_OK;
	}
	if (dm_stop_flag) return dm_err_set(err, DM_EREFUSE, "stopping");
#ifdef DM_TEST
	if (dm_test_offline) return dm_err_set(err, DM_ENOTSUP, "offline, not cached: %s", url);
#endif

	for (int attempt = 0; attempt < 5; attempt++) {
		if (dm_stop_flag) return dm_err_set(err, DM_EREFUSE, "stopping");
		long wait = attempt ? (1L << attempt) : 0;
		if (wait > 60) wait = 60;
		rate_wait();
		const char* av[24];
		int ac = 0;
		av[ac++] = "curl", av[ac++] = "-sS", av[ac++] = "-L";
		av[ac++] = "--connect-timeout", av[ac++] = "20";
		av[ac++] = "--max-time", av[ac++] = "120";
		av[ac++] = "-D", av[ac++] = hp, av[ac++] = "-o", av[ac++] = tp;
		av[ac++] = "-w", av[ac++] = "%{http_code}";
		if (!strcmp(variant, "abbrev"))
			av[ac++] = "-H", av[ac++] = "Accept: application/vnd.npm.install-v1+json; q=1.0, "
										"application/json; q=0.8";
		if (post) {
			av[ac++] = "-H", av[ac++] = "Content-Type: application/json";
			av[ac++] = "--data-binary", av[ac++] = post;
		}
		av[ac++] = url;
		av[ac] = NULL;

		dm_buf out = {0};
		dm_run_opts o = {0};
		o.argv = (char* const*) av, o.out = &out, o.stderr_path = "/dev/null";
		o.timeout_ms = 150000;
		int st = 0;
		int rc = dm_run_argv(&o, &st, err);
		if (rc) {
			dm_buf_free(&out);
			return rc;
		}
		dm_buf_put(&out, "", 1);
		long code = out.p ? strtol((char*) out.p, NULL, 10) : 0;
		dm_buf_free(&out);

		if (st == 0 && (code == 200 || (code >= 300 && code < 500 && code != 429))) {
			if (rename(tp, bp) != 0)
				return dm_err_set(err, DM_EIO, "rename cache: %s", strerror(errno));
			char cs[32];
			snprintf(cs, sizeof cs, "%ld\n", code);
			if ((rc = dm_write_file(cp, cs, strlen(cs), err))) return rc;
			*status = code;
			rc = dm_read_file(bp, body, 0, err);
			if (rc) return rc;
			dm_buf_put(body, "", 1), body->n--;
			return DM_OK;
		}
		long ra = retry_after(hp);
		if (ra > wait) wait = ra;
		unlink(tp);
		if (attempt < 4 && wait) sleep((unsigned) wait);
	}
	return dm_err_set(err, DM_ESUB, "gave up on %s after 5 attempts", url);
}

// status is 200 with *j set, or any other status with *j NULL
static int json_req(
	const char* url, const char* post, const char* key, const char* variant, const char* dir,
	cJSON** j, long* status, dm_error* err
) {
	dm_buf b = {0};
	*j = NULL;
	int rc = http_req(url, post, key, variant, dir, &b, status, err);
	if (!rc && *status == 200) {
		*j = cJSON_Parse((const char*) b.p);
		if (!*j) rc = dm_err_set(err, DM_EINVAL, "bad JSON from %s", url);
	}
	dm_buf_free(&b);
	return rc;
}

static int get_json(
	const char* url, const char* variant, const char* dir, cJSON** j, long* status, dm_error* err
) {
	return json_req(url, NULL, NULL, variant, dir, j, status, err);
}

static void urlenc(char* out, size_t n, const char* s) {
	size_t o = 0;
	for (; *s && o + 4 < n; s++) {
		unsigned char c = (unsigned char) *s;
		if (isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~' || c == '@')
			out[o++] = (char) c;
		else
			o += (size_t) snprintf(out + o, n - o, "%%%02X", c);
	}
	out[o] = 0;
}

static void skip_note(const char* dir, const char* id, const char* what, const char* why) {
	char path[PATH_MAX];
	snprintf(path, sizeof path, "%s/%s.skips", dir, id);
	FILE* f = fopen(path, "a");
	if (!f) return;
	fprintf(f, "%s\t%s\n", what, why);
	fclose(f);
}

// #endregion

// #region resolvers

static const char* kv_get(const dm_source* s, const char* key) {
	for (size_t i = 0; i < s->nkv; i++)
		if (!strcmp(s->kv[i].key, key)) return s->kv[i].val;
	return NULL;
}

static const char* hint_for(const char* url) {
	size_t n = strlen(url);
	if (n > 5 && !strcmp(url + n - 5, ".wasm")) return "wasm";
	if (n > 3 && !strcmp(url + n - 3, ".js")) return "js";
	return "archive";
}

static int emit_item(
	dm_item_emit emit, void* u, const char* url, int64_t size, const char* lineage,
	const char* hint, dm_error* err
) {
	dm_item it;
	memset(&it, 0, sizeof it);
	if (strlen(url) >= sizeof it.url) return dm_err_set(err, DM_ELIMIT, "url over 2 KiB");
	snprintf(it.url, sizeof it.url, "%s", url);
	it.expect_size = size;
	snprintf(it.lineage_key, sizeof it.lineage_key, "%s", lineage);
	snprintf(it.hint, sizeof it.hint, "%s", hint);
	return emit(u, &it);
}

static int cmp_str(const void* a, const void* b) {
	return strcmp(*(char* const*) a, *(char* const*) b);
}

static long long kv_num(const dm_source* s, const char* key) {
	const char* v = kv_get(s, key);
	return v ? atoll(v) : 0;
}

int64_t dm_source_max_bytes(const dm_source* s, int64_t dflt) {
	long long v = kv_num(s, "max_bytes");
	return v > 0 ? (int64_t) v : dflt;
}

// the GitHub release tag of a download URL, else the URL itself
static void release_key(const char* url, char* out, size_t n) {
	const char* t = strstr(url, "/download/");
	if (!t) {
		snprintf(out, n, "%s", url);
		return;
	}
	t += 10;
	size_t k = strcspn(t, "/");
	if (k >= n) k = n - 1;
	memcpy(out, t, k);
	out[k] = 0;
}

// caps a list-kind resolver: max_bytes drops items whose known size is over the cap, limit keeps
// the first N releases in resolver order
typedef struct filt {
	dm_item_emit emit;
	void* u;
	int64_t max_bytes; // 0: no cap
	long long limit;   // 0: no cap
	char** keys;
	size_t nkeys;
	size_t over_size, over_limit;
} filt;

static int filt_emit(void* u, const dm_item* it) {
	filt* f = u;
	if (f->max_bytes && it->expect_size > f->max_bytes) {
		f->over_size++;
		return DM_OK;
	}
	if (f->limit) {
		char key[2048];
		release_key(it->url, key, sizeof key);
		size_t i = 0;
		while (i < f->nkeys && strcmp(f->keys[i], key)) i++;
		if (i == f->nkeys) {
			if ((long long) f->nkeys == f->limit) {
				f->over_limit++;
				return DM_OK;
			}
			char** nk = realloc(f->keys, (f->nkeys + 1) * sizeof *nk);
			if (!nk) return DM_ENOMEM;
			f->keys = nk;
			f->keys[f->nkeys] = strdup(key);
			if (!f->keys[f->nkeys]) return DM_ENOMEM;
			f->nkeys++;
		}
	}
	return f->emit(f->u, it);
}

// dotted numbers first; a version with a suffix (a1, -rc.1) sorts below the bare one
static int ver_cmp(const char* a, const char* b) {
	long long x[3] = {0}, y[3] = {0};
	const char *pa = a, *pb = b;
	for (int i = 0; i < 3; i++) {
		char *ea, *eb;
		if (isdigit((unsigned char) *pa)) x[i] = strtoll(pa, &ea, 10), pa = ea;
		if (*pa == '.') pa++;
		if (isdigit((unsigned char) *pb)) y[i] = strtoll(pb, &eb, 10), pb = eb;
		if (*pb == '.') pb++;
	}
	for (int i = 0; i < 3; i++)
		if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
	if (!*pa != !*pb) return *pa ? -1 : 1;
	int c = strcmp(pa, pb);
	return c < 0 ? -1 : c > 0;
}

static int cmp_ver_desc(const void* a, const void* b) {
	return ver_cmp(*(const char* const*) b, *(const char* const*) a);
}

static int r_list(const dm_source* src, dm_item_emit emit, void* u, dm_error* err) {
	const char* file = kv_get(src, "file");
	char path[PATH_MAX];
	snprintf(path, sizeof path, "%s/%s", src->base_dir, file);
	dm_buf b = {0};
	int rc = dm_read_file(path, &b, 64 << 20, err);
	if (rc) return rc;
	dm_buf_put(&b, "", 1), b.n--;
	char* p = (char*) b.p;
	while (p && *p) {
		char* eol = strchr(p, '\n');
		if (eol) *eol = 0;
		char* tab = strchr(p, '\t');
		int64_t size = -1;
		if (tab) {
			*tab++ = 0;
			size = strtoll(tab, NULL, 10);
		}
		while (*p == ' ' || *p == '\r') p++;
		size_t n = strlen(p);
		while (n && (p[n - 1] == ' ' || p[n - 1] == '\r')) p[--n] = 0;
		if (*p && *p != '#' && (rc = emit_item(emit, u, p, size, "", hint_for(p), err))) break;
		p = eol ? eol + 1 : NULL;
	}
	dm_buf_free(&b);
	return rc;
}

#define TPL_MAX_VARS 32

static int r_template(const dm_source* src, dm_item_emit emit, void* u, dm_error* err) {
	const char* tpl = kv_get(src, "template");
	char* copy = strdup(kv_get(src, "vars") ? kv_get(src, "vars") : "");
	if (!copy) return dm_err_set(err, DM_ENOMEM, "out of memory");
	char *names[TPL_MAX_VARS], **vals[TPL_MAX_VARS];
	size_t nvals[TPL_MAX_VARS], capv[TPL_MAX_VARS], nn = 0;
	int rc = DM_OK;
	// "k=v" lines; names keep first-seen order and each keeps its values in order
	for (char* p = copy; *p;) {
		char* eol = strchr(p, '\n');
		if (eol) *eol = 0;
		char* eq = strchr(p, '=');
		if (!eq) {
			rc = dm_err_set(err, DM_EINVAL, "bad vars line in %s", src->id);
			break;
		}
		*eq = 0;
		size_t k = 0;
		while (k < nn && strcmp(names[k], p)) k++;
		if (k == nn) {
			if (nn == TPL_MAX_VARS) {
				rc = dm_err_set(err, DM_ELIMIT, "more than %d template variables", TPL_MAX_VARS);
				break;
			}
			names[nn] = p, vals[nn] = NULL, nvals[nn] = capv[nn] = 0;
			nn++;
		}
		if (nvals[k] == capv[k]) {
			capv[k] = capv[k] ? capv[k] * 2 : 8;
			vals[k] = realloc(vals[k], capv[k] * sizeof **vals);
			if (!vals[k]) {
				rc = dm_err_set(err, DM_ENOMEM, "out of memory");
				break;
			}
		}
		vals[k][nvals[k]++] = eq + 1;
		if (!eol) break;
		p = eol + 1;
	}
	// odometer over every combination of the values
	double total = 1;
	for (size_t k = 0; !rc && k < nn; k++) total *= (double) nvals[k];
	if (!rc && total > 1000000)
		rc = dm_err_set(err, DM_ELIMIT, "%s expands to %.0f urls", src->id, total);
	if (!rc && total == 0) goto out;
	size_t idx[TPL_MAX_VARS] = {0};
	while (!rc) {
		dm_buf url = {0};
		for (const char* s = tpl; *s; s++) {
			if (*s != '{') {
				dm_buf_put(&url, s, 1);
				continue;
			}
			const char* close = strchr(s, '}');
			size_t k = 0, nl = close ? (size_t) (close - s - 1) : 0;
			while (close && k < nn && !(strlen(names[k]) == nl && !strncmp(names[k], s + 1, nl)))
				k++;
			if (!close || k == nn) {
				dm_buf_free(&url);
				rc = dm_err_set(err, DM_EINVAL, "%s: placeholder without a var", src->id);
				break;
			}
			dm_buf_put(&url, vals[k][idx[k]], strlen(vals[k][idx[k]]));
			s = close;
		}
		if (!rc) {
			dm_buf_put(&url, "", 1);
			rc =
				emit_item(emit, u, (const char*) url.p, -1, "", hint_for((const char*) url.p), err);
		}
		dm_buf_free(&url);
		size_t k = 0;
		while (k < nn && ++idx[k] == nvals[k]) idx[k++] = 0;
		if (k == nn) break;
	}
out:
	for (size_t k = 0; k < nn; k++) free(vals[k]);
	free(copy);
	return rc;
}

static int r_archive(const dm_source* src, dm_item_emit emit, void* u, dm_error* err) {
	return emit_item(emit, u, kv_get(src, "url"), -1, "", "archive", err);
}

static int walk_local(const char* dir, int depth, dm_item_emit emit, void* u, dm_error* err) {
	if (depth > 8) return DM_OK;
	DIR* d = opendir(dir);
	if (!d) return dm_err_set(err, DM_EIO, "opendir %s: %s", dir, strerror(errno));
	int rc = DM_OK;
	struct dirent* de;
	while (!rc && (de = readdir(d))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
		char full[PATH_MAX + 300];
		snprintf(full, sizeof full, "%s/%s", dir, de->d_name);
		struct stat st;
		if (lstat(full, &st)) continue;
		if (S_ISDIR(st.st_mode))
			rc = walk_local(full, depth + 1, emit, u, err);
		else if (S_ISREG(st.st_mode)) {
			char url[sizeof full + 8];
			snprintf(url, sizeof url, "file://%s", full);
			rc = emit_item(emit, u, url, st.st_size, "", hint_for(full), err);
		}
	}
	closedir(d);
	return rc;
}

static int r_local(const dm_source* src, dm_item_emit emit, void* u, dm_error* err) {
	const char* path = kv_get(src, "path");
	const char* root = getenv("DERIVED_ROOT");
	if (!root || !*root) return dm_err_set(err, DM_EREFUSE, "local needs DERIVED_ROOT");
	char dir[PATH_MAX + 32], import[PATH_MAX], real[PATH_MAX];
	snprintf(dir, sizeof dir, "%s/keep/import", root);
	if (!realpath(dir, import)) return dm_err_set(err, DM_EREFUSE, "local import dir is missing");
	if (path[0] != '/' || !realpath(path, real))
		return dm_err_set(err, DM_EREFUSE, "local path must be an existing absolute path");
	size_t n = strlen(import);
	if (strncmp(real, import, n) || (real[n] && real[n] != '/'))
		return dm_err_set(err, DM_EREFUSE, "local path is outside keep/import");
	return walk_local(real, 0, emit, u, err);
}

typedef struct npm_vt {
	const char *ver, *t;
} npm_vt;

static int cmp_vt(const void* a, const void* b) {
	return strcmp(((const npm_vt*) a)->t, ((const npm_vt*) b)->t);
}

typedef struct npm_cfg {
	const char* versions; // all, latest or last:N
	const char* mode;     // wasm-files or tarball
	int scan_js;
	long long limit; // newest N versions after selection; 0: none
	int probe;       // stop after the newest 3 versions when none of them lists a module
} npm_cfg;

typedef struct npm_stat {
	size_t listings, probed_out, saved;
} npm_stat;

// the picks are newest first: the dist-tag latest, then by version (all), or by publish time
// (last:N). For `all` the probe stops after three listings with no module and counts the rest.
static int npm_expand(
	const char* pkg, const npm_cfg* cfg, const char* sid, const char* dir, dm_item_emit emit,
	void* u, npm_stat* st, dm_error* err
) {
	int lastn = !strncmp(cfg->versions, "last:", 5) ? atoi(cfg->versions + 5) : 0;
	char enc[512], reg[700];
	urlenc(enc, sizeof enc, pkg);
	snprintf(reg, sizeof reg, "https://registry.npmjs.org/%s", enc);

	cJSON* doc = NULL;
	long status = 0;
	int rc = get_json(reg, lastn ? "full" : "abbrev", dir, &doc, &status, err);
	if (rc) return rc;
	if (!doc) return dm_err_set(err, DM_EIO, "registry %ld for %s", status, pkg);
	cJSON* vs = cJSON_GetObjectItemCaseSensitive(doc, "versions");
	if (!vs) {
		cJSON_Delete(doc);
		return dm_err_set(err, DM_EINVAL, "%s: no versions object", pkg);
	}
	cJSON* tags = cJSON_GetObjectItemCaseSensitive(doc, "dist-tags");
	cJSON* lat = tags ? cJSON_GetObjectItemCaseSensitive(tags, "latest") : NULL;
	const char* latest = lat && lat->valuestring ? lat->valuestring : NULL;

	size_t n = 0, cap = 0;
	const char** pick = NULL;
	if (!strcmp(cfg->versions, "latest")) {
		if (latest) {
			pick = malloc(sizeof *pick);
			if (pick) pick[0] = latest, n = 1;
		}
	}
	else if (!strcmp(cfg->versions, "all")) {
		for (cJSON* c = vs->child; c; c = c->next) {
			if (n == cap) {
				cap = cap ? cap * 2 : 64;
				const char** np = realloc(pick, cap * sizeof *pick);
				if (!np) break;
				pick = np;
			}
			pick[n++] = c->string;
		}
		if (n) qsort(pick, n, sizeof *pick, cmp_ver_desc);
		for (size_t i = 0; latest && i < n; i++)
			if (!strcmp(pick[i], latest)) {
				memmove(pick + 1, pick, i * sizeof *pick);
				pick[0] = latest;
				break;
			}
	}
	else {
		cJSON* tm = cJSON_GetObjectItemCaseSensitive(doc, "time");
		npm_vt* vt = NULL;
		for (cJSON* c = tm ? tm->child : NULL; c; c = c->next) {
			if (!cJSON_GetObjectItemCaseSensitive(vs, c->string) || !c->valuestring) continue;
			npm_vt* nv = realloc(vt, (n + 1) * sizeof *vt);
			if (!nv) break;
			vt = nv;
			vt[n].ver = c->string, vt[n].t = c->valuestring;
			n++;
		}
		if (n) qsort(vt, n, sizeof *vt, cmp_vt);
		size_t from = n > (size_t) lastn ? n - (size_t) lastn : 0;
		n -= from;
		pick = malloc((n ? n : 1) * sizeof *pick);
		for (size_t i = 0; pick && i < n; i++) pick[i] = vt[n + from - 1 - i].ver;
		free(vt);
	}
	if (!pick && n) {
		cJSON_Delete(doc);
		return dm_err_set(err, DM_ENOMEM, "out of memory");
	}
	if (cfg->limit && n > (size_t) cfg->limit) n = (size_t) cfg->limit;

	size_t emitted = 0;
	for (size_t i = 0; !rc && i < n; i++) {
		const char* ver = pick[i];
		if (cfg->probe && i == 3 && !emitted) {
			st->probed_out++;
			st->saved += n - 3;
			break;
		}
		cJSON* vo = cJSON_GetObjectItemCaseSensitive(vs, ver);
		if (!strcmp(cfg->mode, "tarball")) {
			cJSON* dist = vo ? cJSON_GetObjectItemCaseSensitive(vo, "dist") : NULL;
			cJSON* tb = dist ? cJSON_GetObjectItemCaseSensitive(dist, "tarball") : NULL;
			if (tb && tb->valuestring)
				rc = emit_item(emit, u, tb->valuestring, -1, pkg, "archive", err);
			continue;
		}
		char js[700];
		snprintf(
			js, sizeof js, "https://data.jsdelivr.com/v1/packages/npm/%s@%s?structure=flat", pkg,
			ver
		);
		cJSON* lst = NULL;
		long lst_status = 0;
		st->listings++;
		rc = get_json(js, "", dir, &lst, &lst_status, err);
		if (rc) break;
		if (!lst) {
			skip_note(dir, sid, ver, "jsdelivr listing failed");
			continue;
		}
		cJSON* files = cJSON_GetObjectItemCaseSensitive(lst, "files");
		for (cJSON* f = files ? files->child : NULL; !rc && f; f = f->next) {
			cJSON* nm = cJSON_GetObjectItemCaseSensitive(f, "name");
			cJSON* sz = cJSON_GetObjectItemCaseSensitive(f, "size");
			if (!nm || !nm->valuestring) continue;
			const char* name = nm->valuestring;
			size_t l = strlen(name);
			int is_wasm = l > 5 && !strcmp(name + l - 5, ".wasm");
			int is_big_js = cfg->scan_js && l > 3 && !strcmp(name + l - 3, ".js") && sz &&
							sz->valuedouble > 32768;
			if (!is_wasm && !is_big_js) continue;
			char url[2048];
			snprintf(url, sizeof url, "https://cdn.jsdelivr.net/npm/%s@%s%s", pkg, ver, name);
			rc = emit_item(
				emit, u, url, sz ? (int64_t) sz->valuedouble : -1, pkg, is_wasm ? "wasm" : "js", err
			);
			emitted++;
		}
		cJSON_Delete(lst);
	}
	free((void*) pick);
	cJSON_Delete(doc);
	return rc;
}

static int r_npm(const dm_source* src, const char* dir, dm_item_emit emit, void* u, dm_error* err) {
	npm_cfg cfg = {
		kv_get(src, "versions"), kv_get(src, "mode"),
		kv_get(src, "scan_js") && !strcmp(kv_get(src, "scan_js"), "true"), kv_num(src, "limit"), 0
	};
	npm_stat st = {0};
	return npm_expand(kv_get(src, "package"), &cfg, src->id, dir, emit, u, &st, err);
}

static int r_search(
	const dm_source* src, const char* dir, dm_item_emit emit, void* u, dm_error* err
) {
	const char* queries = kv_get(src, "queries");
	const char* mx = kv_get(src, "max");
	long maxn = mx ? atol(mx) : 1000;
	arena a = {0};
	char** names = NULL;
	size_t nn = 0, cap = 0;
	int rc = DM_OK;
	char* copy = strdup(queries);
	if (!copy) {
		arena_free(&a);
		return dm_err_set(err, DM_ENOMEM, "out of memory");
	}
	dm_buf rep = {0};
	for (char* q = strtok(copy, "\n"); !rc && q; q = strtok(NULL, "\n")) {
		size_t qhits = 0;
		for (int w = 0; !rc && w < 3; w++) {
			for (long from = 0; !rc && from < maxn; from += 250) {
				char enc[1024], url[1400];
				urlenc(enc, sizeof enc, q);
				snprintf(
					url, sizeof url,
					"https://registry.npmjs.org/-/v1/search?text=%s&size=250&from=%ld"
					"&quality=%d&popularity=%d&maintenance=%d",
					enc, from, w == 0, w == 1, w == 2
				);
				cJSON* doc = NULL;
				long st = 0;
				rc = get_json(url, "", dir, &doc, &st, err);
				if (rc) break;
				if (!doc) {
					skip_note(dir, src->id, q, "search page failed");
					break;
				}
				cJSON* objs = cJSON_GetObjectItemCaseSensitive(doc, "objects");
				size_t got = 0;
				for (cJSON* o = objs ? objs->child : NULL; o; o = o->next, got++) {
					cJSON* pk = cJSON_GetObjectItemCaseSensitive(o, "package");
					cJSON* nm = pk ? cJSON_GetObjectItemCaseSensitive(pk, "name") : NULL;
					if (!nm || !nm->valuestring) continue;
					if (nn == cap) {
						cap = cap ? cap * 2 : 1024;
						names = realloc(names, cap * sizeof *names);
						if (!names) {
							rc = dm_err_set(err, DM_ENOMEM, "out of memory");
							break;
						}
					}
					char* s = arena_strdup(&a, nm->valuestring, strlen(nm->valuestring));
					if (!s) {
						rc = dm_err_set(err, DM_ENOMEM, "out of memory");
						break;
					}
					names[nn++] = s;
					qhits++;
				}
				cJSON_Delete(doc);
				if (got < 250) break;
			}
		}
		dm_buf_printf(&rep, "query\t%s\thits\t%zu\n", q, qhits);
	}
	free(copy);
	if (!rc && nn) qsort(names, nn, sizeof *names, cmp_str);

	// keywords queries: the stanza's versions and mode apply to each name the search returned
	npm_cfg cfg = {
		kv_get(src, "versions") ? kv_get(src, "versions") : "latest",
		kv_get(src, "mode") ? kv_get(src, "mode") : "wasm-files",
		kv_get(src, "scan_js") && !strcmp(kv_get(src, "scan_js"), "true"), kv_num(src, "limit"), 0
	};
	cfg.probe = !strcmp(cfg.mode, "wasm-files");
	npm_stat ns = {0};
	char last[400] = "";
	size_t uniq = 0;
	for (size_t i = 0; !rc && i < nn; i++) {
		if (!strcmp(names[i], last)) continue;
		snprintf(last, sizeof last, "%s", names[i]);
		uniq++;
		rc = npm_expand(names[i], &cfg, src->id, dir, emit, u, &ns, err);
		if (rc == DM_EIO || rc == DM_EINVAL) {
			skip_note(dir, src->id, names[i], "registry document unreadable");
			rc = DM_OK;
		}
	}
	dm_buf_printf(
		&rep, "names\t%zu\nlistings\t%zu\nprobed_out\t%zu\nlistings_saved\t%zu\n", uniq,
		ns.listings, ns.probed_out, ns.saved
	);
	char sp[PATH_MAX];
	snprintf(sp, sizeof sp, "%s/%s.stats", dir, src->id);
	int wr = dm_write_file(sp, rep.p ? rep.p : (const uint8_t*) "", rep.n, err);
	if (!rc && wr) rc = wr;
	dm_buf_free(&rep);
	free(names);
	arena_free(&a);
	return rc;
}

static int r_pyodide(
	const dm_source* src, const char* dir, dm_item_emit emit, void* u, dm_error* err
) {
	const char* pkg = kv_get(src, "package") ? kv_get(src, "package") : "pyodide";
	char lst[256];
	snprintf(lst, sizeof lst, "https://data.jsdelivr.com/v1/packages/npm/%s", pkg);
	cJSON* doc = NULL;
	long st = 0;
	int rc = get_json(lst, "", dir, &doc, &st, err);
	if (rc) return rc;
	if (!doc) return dm_err_set(err, DM_EIO, "jsdelivr %ld for %s", st, pkg);
	cJSON* vs = cJSON_GetObjectItemCaseSensitive(doc, "versions");
	size_t nv = 0;
	for (cJSON* v = vs ? vs->child : NULL; v; v = v->next) nv++;
	const char** vers = malloc((nv ? nv : 1) * sizeof *vers);
	if (!vers) {
		cJSON_Delete(doc);
		return dm_err_set(err, DM_ENOMEM, "out of memory");
	}
	size_t nk = 0;
	for (cJSON* v = vs ? vs->child : NULL; v; v = v->next) {
		cJSON* ver = cJSON_GetObjectItemCaseSensitive(v, "version");
		if (ver && ver->valuestring) vers[nk++] = ver->valuestring;
	}
	if (nk) qsort(vers, nk, sizeof *vers, cmp_ver_desc);
	long long lim = kv_num(src, "limit");
	if (lim && nk > (size_t) lim) nk = (size_t) lim;
	for (size_t vi = 0; !rc && vi < nk; vi++) {
		const char* vv = vers[vi];
		char base[256], url[600];
		snprintf(base, sizeof base, "https://cdn.jsdelivr.net/pyodide/v%s/full/", vv);
		cJSON* lock = NULL;
		snprintf(url, sizeof url, "%spyodide-lock.json", base);
		rc = get_json(url, "", dir, &lock, &st, err);
		if (rc) break;
		if (!lock && st == 404) {
			snprintf(url, sizeof url, "%srepodata.json", base);
			rc = get_json(url, "", dir, &lock, &st, err);
			if (rc) break;
		}
		if (!lock) {
			skip_note(dir, src->id, vv, "lock or repodata unreadable");
			continue;
		}
		cJSON* pk = cJSON_GetObjectItemCaseSensitive(lock, "packages");
		for (cJSON* p = pk ? pk->child : NULL; !rc && p; p = p->next) {
			cJSON* fn = cJSON_GetObjectItemCaseSensitive(p, "file_name");
			if (!fn || !fn->valuestring) continue;
			snprintf(url, sizeof url, "%s%s", base, fn->valuestring);
			rc = emit_item(emit, u, url, -1, "pyodide", "archive", err);
		}
		if (!rc) {
			snprintf(url, sizeof url, "%spyodide.asm.wasm", base);
			rc = emit_item(emit, u, url, -1, "pyodide", "wasm", err);
		}
		cJSON_Delete(lock);
	}
	free(vers);
	cJSON_Delete(doc);
	return rc;
}

typedef struct conda_ent {
	cJSON* p;
	double ts;
	size_t idx;
} conda_ent;

// #region wasmer

// the page query carries each package's .webc URLs, so a package needs no call of its own. Pages go
// by offset: cursor paging ends after about 1,136 of the 54,614 packages (hasNextPage false,
// 2026-11-25)
#define WASMER_PAGE 50
static const char wasmer_endpoint[] = "https://registry.wasmer.io/graphql";
static const char wasmer_latest[] =
	"query($first: Int!, $offset: Int!) { packages(first: $first, "
	"offset: $offset) { edges { node { packageName namespace lastVersion { version piritaManifest "
	"webcV3 { webcUrl fileSize } webc { webcUrl fileSize } } } } } }";
static const char wasmer_all[] =
	"query($first: Int!, $offset: Int!) { packages(first: $first, "
	"offset: $offset) { edges { node { packageName namespace versions { version yankedAt "
	"piritaManifest webcV3 { webcUrl fileSize } webc { webcUrl fileSize } } } } } }";

// skip_namespaces is one namespace per line
static int ns_skipped(const char* list, const char* ns) {
	size_t n = strlen(ns);
	for (const char* p = list; p && *p;) {
		const char* e = strchr(p, '\n');
		size_t l = e ? (size_t) (e - p) : strlen(p);
		if (l == n && !strncmp(p, ns, n)) return 1;
		p = e ? e + 1 : p + l;
	}
	return 0;
}

// the v3 .webc of a version when it has one, else its v2 .webc; NULL when neither
static cJSON* wasmer_webc(cJSON* ver) {
	cJSON* w = cJSON_GetObjectItemCaseSensitive(ver, "webcV3");
	if (!cJSON_IsObject(w)) w = cJSON_GetObjectItemCaseSensitive(ver, "webc");
	return cJSON_IsObject(w) ? w : NULL;
}

// the listing's piritaManifest (a JSON string) names the package entrypoint and each command's
// runner; a WASI command entrypoint is one whose command runs under https://webc.org/runner/wasi.
// (The listing's own `commands` field is empty for packages that do declare one, and its `module`
// is null.)
static int wasmer_wasi_entry(cJSON* ver) {
	cJSON* pm = cJSON_GetObjectItemCaseSensitive(ver, "piritaManifest");
	if (!cJSON_IsString(pm) || !pm->valuestring) return 0;
	cJSON* m = cJSON_Parse(pm->valuestring);
	if (!m) return 0;
	int wasi = 0;
	cJSON* ep = cJSON_GetObjectItemCaseSensitive(m, "entrypoint");
	cJSON* cmds = cJSON_GetObjectItemCaseSensitive(m, "commands");
	cJSON* c = cJSON_IsString(ep) && cJSON_IsObject(cmds)
				   ? cJSON_GetObjectItemCaseSensitive(cmds, ep->valuestring)
				   : NULL;
	cJSON* runner = cJSON_IsObject(c) ? cJSON_GetObjectItemCaseSensitive(c, "runner") : NULL;
	if (cJSON_IsString(runner) && runner->valuestring &&
		strstr(runner->valuestring, "/runner/wasi"))
		wasi = 1;
	cJSON_Delete(m);
	return wasi;
}

typedef struct wasmer_item {
	char *url, *lineage;
	int64_t size;
} wasmer_item;

typedef struct wasmer_q {
	wasmer_item* v;
	size_t n, cap;
} wasmer_q;

// items wait in two lists so the WASI command packages go out first
static int wasmer_queue(wasmer_q q[2], const char* lineage, cJSON* ver, dm_error* err) {
	cJSON* w = wasmer_webc(ver);
	cJSON* url = w ? cJSON_GetObjectItemCaseSensitive(w, "webcUrl") : NULL;
	cJSON* size = w ? cJSON_GetObjectItemCaseSensitive(w, "fileSize") : NULL;
	if (!cJSON_IsString(url)) return DM_OK;
	wasmer_q* l = &q[wasmer_wasi_entry(ver) ? 0 : 1];
	if (l->n == l->cap) {
		size_t nc = l->cap ? l->cap * 2 : 256;
		wasmer_item* t = realloc(l->v, nc * sizeof *t);
		if (!t) return dm_err_set(err, DM_ENOMEM, "out of memory");
		l->v = t;
		l->cap = nc;
	}
	wasmer_item* it = &l->v[l->n];
	it->url = strdup(url->valuestring);
	it->lineage = strdup(lineage);
	it->size = cJSON_IsNumber(size) ? (int64_t) size->valuedouble : -1;
	if (!it->url || !it->lineage) {
		free(it->url);
		free(it->lineage);
		return dm_err_set(err, DM_ENOMEM, "out of memory");
	}
	l->n++;
	return DM_OK;
}

// pages of `packages` from the GraphQL endpoint; `limit` counts packages, not items
static int r_wasmer(
	const dm_source* src, const char* dir, dm_item_emit emit, void* u, dm_error* err
) {
	const char* vm = kv_get(src, "versions") ? kv_get(src, "versions") : "latest";
	int all = !strcmp(vm, "all");
	const char* skip_ns = kv_get(src, "skip_namespaces");
	long long remaining = kv_num(src, "limit");
	if (remaining <= 0) remaining = LLONG_MAX;
	long long offset = 0, pkgs = 0, vers = 0, skipped_ns = 0;
	int more = 1, rc = DM_OK;
	wasmer_q q[2] = {{0}, {0}};
	while (more && remaining > 0 && !rc) {
		int first = remaining < WASMER_PAGE ? (int) remaining : WASMER_PAGE;
		cJSON* req = cJSON_CreateObject();
		cJSON* vars = cJSON_CreateObject();
		cJSON_AddStringToObject(req, "query", all ? wasmer_all : wasmer_latest);
		cJSON_AddItemToObject(req, "variables", vars);
		cJSON_AddNumberToObject(vars, "first", first);
		cJSON_AddNumberToObject(vars, "offset", (double) offset);
		char* body = cJSON_PrintUnformatted(req);
		cJSON_Delete(req);
		if (!body) {
			rc = dm_err_set(err, DM_ENOMEM, "out of memory");
			break;
		}
		char key[256];
		snprintf(key, sizeof key, "packages first=%d offset=%lld versions=%s", first, offset, vm);
		cJSON* doc = NULL;
		long st = 0;
		rc = json_req(wasmer_endpoint, body, key, "gql", dir, &doc, &st, err);
		free(body);
		if (rc) break;
		if (!doc) {
			rc = dm_err_set(err, DM_EIO, "wasmer HTTP %ld", st);
			break;
		}
		cJSON* data = cJSON_GetObjectItemCaseSensitive(doc, "data");
		cJSON* pk =
			cJSON_IsObject(data) ? cJSON_GetObjectItemCaseSensitive(data, "packages") : NULL;
		cJSON* edges = cJSON_IsObject(pk) ? cJSON_GetObjectItemCaseSensitive(pk, "edges") : NULL;
		if (!cJSON_IsArray(edges)) {
			rc = dm_err_set(err, DM_ESUB, "wasmer: no packages in the response");
			cJSON_Delete(doc);
			break;
		}
		size_t got_edges = 0;
		for (cJSON* e = edges->child; !rc && e && remaining > 0; e = e->next) {
			cJSON* node = cJSON_GetObjectItemCaseSensitive(e, "node");
			cJSON* ns = cJSON_GetObjectItemCaseSensitive(node, "namespace");
			cJSON* nm = cJSON_GetObjectItemCaseSensitive(node, "packageName");
			got_edges++, remaining--, pkgs++;
			if (!cJSON_IsString(ns) || !cJSON_IsString(nm)) continue;
			char lineage[256];
			snprintf(lineage, sizeof lineage, "%s/%s", ns->valuestring, nm->valuestring);
			if (ns_skipped(skip_ns, ns->valuestring)) {
				skipped_ns++;
				continue;
			}
			if (!all) {
				cJSON* lv = cJSON_GetObjectItemCaseSensitive(node, "lastVersion");
				if (cJSON_IsObject(lv) && wasmer_webc(lv)) {
					rc = wasmer_queue(q, lineage, lv, err);
					vers++;
				}
				else
					skip_note(dir, src->id, "no-webc", lineage);
				continue;
			}
			cJSON* vs = cJSON_GetObjectItemCaseSensitive(node, "versions");
			int any = 0;
			for (cJSON* v = cJSON_IsArray(vs) ? vs->child : NULL; !rc && v; v = v->next) {
				cJSON* y = cJSON_GetObjectItemCaseSensitive(v, "yankedAt");
				if (y && !cJSON_IsNull(y)) continue;
				if (!wasmer_webc(v)) continue;
				rc = wasmer_queue(q, lineage, v, err);
				vers++, any = 1;
			}
			if (!any) skip_note(dir, src->id, "no-webc", lineage);
		}
		// the end is an empty page; hasNextPage is not trusted (see above)
		offset += (long long) got_edges;
		more = got_edges > 0;
		cJSON_Delete(doc);
	}
	// what the listing gave goes out even after an error, WASI command packages first
	int erc = DM_OK;
	for (int k = 0; k < 2; k++) {
		for (size_t i = 0; i < q[k].n; i++) {
			if (!erc)
				erc = emit_item(
					emit, u, q[k].v[i].url, q[k].v[i].size, q[k].v[i].lineage, "webc", err
				);
			free(q[k].v[i].url);
			free(q[k].v[i].lineage);
		}
		free(q[k].v);
	}
	if (!rc) rc = erc;
	char path[PATH_MAX];
	snprintf(path, sizeof path, "%s/%s.stats", dir, src->id);
	FILE* f = fopen(path, "w");
	if (f) {
		fprintf(
			f, "packages %lld\nversions %lld\nwasi_entrypoint %zu\nskipped_namespace %lld\n", pkgs,
			vers, q[0].n, skipped_ns
		);
		fclose(f);
	}
	return rc;
}

// #endregion

// newest first; equal timestamps keep repodata order
static int cmp_conda_desc(const void* a, const void* b) {
	const conda_ent *x = a, *y = b;
	if (x->ts != y->ts) return x->ts < y->ts ? 1 : -1;
	return x->idx < y->idx ? -1 : x->idx > y->idx;
}

static int r_conda(
	const dm_source* src, const char* dir, dm_item_emit emit, void* u, dm_error* err
) {
	const char* chan = kv_get(src, "channel");
	const char* sub = kv_get(src, "subdir");
	char url[700];
	snprintf(url, sizeof url, "%s/%s/repodata.json", chan, sub);
	cJSON* rd = NULL;
	long st = 0;
	int rc = get_json(url, "", dir, &rd, &st, err);
	if (rc) return rc;
	if (!rd && st == 404) {
		snprintf(url, sizeof url, "%s/%s/current_repodata.json", chan, sub);
		rc = get_json(url, "", dir, &rd, &st, err);
		if (rc) return rc;
	}
	if (!rd) return dm_err_set(err, DM_EIO, "repodata %ld for %s/%s", st, chan, sub);
	const char* objs[] = {"packages", "packages.conda"};
	size_t ne = 0;
	for (size_t o = 0; o < 2; o++) {
		cJSON* pk = cJSON_GetObjectItemCaseSensitive(rd, objs[o]);
		for (cJSON* p = pk ? pk->child : NULL; p; p = p->next) ne++;
	}
	conda_ent* ce = malloc((ne ? ne : 1) * sizeof *ce);
	if (!ce) {
		cJSON_Delete(rd);
		return dm_err_set(err, DM_ENOMEM, "out of memory");
	}
	ne = 0;
	for (size_t o = 0; o < 2; o++) {
		cJSON* pk = cJSON_GetObjectItemCaseSensitive(rd, objs[o]);
		for (cJSON* p = pk ? pk->child : NULL; p; p = p->next) {
			cJSON* ts = cJSON_GetObjectItemCaseSensitive(p, "timestamp");
			ce[ne] = (conda_ent){p, ts ? ts->valuedouble : 0, ne};
			ne++;
		}
	}
	if (ne) qsort(ce, ne, sizeof *ce, cmp_conda_desc);
	long long lim = kv_num(src, "limit");
	if (lim && ne > (size_t) lim) ne = (size_t) lim;
	for (size_t i = 0; !rc && i < ne; i++) {
		cJSON* p = ce[i].p;
		// repodata keys each entry by its file name; entries carry no "fn" field
		cJSON* sz = cJSON_GetObjectItemCaseSensitive(p, "size");
		cJSON* nm = cJSON_GetObjectItemCaseSensitive(p, "name");
		char file[700];
		snprintf(file, sizeof file, "%s/%s/%s", chan, sub, p->string);
		rc = emit_item(
			emit, u, file, sz ? (int64_t) sz->valuedouble : -1,
			nm && nm->valuestring ? nm->valuestring : "", "archive", err
		);
	}
	free(ce);
	cJSON_Delete(rd);
	return rc;
}

int dm_resolve_source(
	const dm_source* src, const char* cache_dir, dm_item_emit emit, void* u, dm_error* err
) {
	if (!src || !cache_dir || !emit) return dm_err_set(err, DM_EINVAL, "null argument");
	int listy = !strcmp(src->kind, "url-list") || !strcmp(src->kind, "github-releases") ||
				!strcmp(src->kind, "url-template") || !strcmp(src->kind, "archive") ||
				!strcmp(src->kind, "local");
	filt f = {
		.emit = emit,
		.u = u,
		.max_bytes = kv_num(src, "max_bytes"),
		.limit = listy ? kv_num(src, "limit") : 0
	};
	int rc;
	if (!strcmp(src->kind, "url-list") || !strcmp(src->kind, "github-releases"))
		rc = r_list(src, filt_emit, &f, err);
	else if (!strcmp(src->kind, "url-template"))
		rc = r_template(src, filt_emit, &f, err);
	else if (!strcmp(src->kind, "archive"))
		rc = r_archive(src, filt_emit, &f, err);
	else if (!strcmp(src->kind, "local"))
		rc = r_local(src, filt_emit, &f, err);
	else if (!strcmp(src->kind, "npm"))
		rc = r_npm(src, cache_dir, filt_emit, &f, err);
	else if (!strcmp(src->kind, "npm-search"))
		rc = r_search(src, cache_dir, filt_emit, &f, err);
	else if (!strcmp(src->kind, "pyodide"))
		rc = r_pyodide(src, cache_dir, filt_emit, &f, err);
	else if (!strcmp(src->kind, "conda"))
		rc = r_conda(src, cache_dir, filt_emit, &f, err);
	else if (!strcmp(src->kind, "wasmer"))
		rc = r_wasmer(src, cache_dir, filt_emit, &f, err);
	else
		rc = dm_err_set(err, DM_ENOTSUP, "kind '%s' is not implemented", src->kind);
	if (f.over_size || f.over_limit) {
		char why[128];
		snprintf(why, sizeof why, "%zu over max_bytes, %zu past limit", f.over_size, f.over_limit);
		skip_note(cache_dir, src->id, "caps", why);
	}
	for (size_t i = 0; i < f.nkeys; i++) free(f.keys[i]);
	free(f.keys);
	return rc;
}

// #endregion
