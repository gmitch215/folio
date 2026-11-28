#include "adapt.h"
#include "engine.h"
#include "instr.h"
#include "log.h"
#include "m13.h"
#include "safeio.h"
#include "stage.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char** environ;

#define IMAGE_MAX (1ULL << 30)
#define COUNTERS_MAX (64u << 20)
#define RUN_MAX_S 1800

// #region manifest

static int name_ok(const char* s, size_t max) {
	size_t n = strlen(s);
	if (!n || n > max) return 0;
	for (size_t i = 0; i < n; i++) {
		char c = s[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
			  c == '.' || c == '_' || c == '-'))
			return 0;
	}
	return 1;
}

static int hex64(const char* s) {
	if (!s || strlen(s) != 64) return 0;
	for (int i = 0; i < 64; i++)
		if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return 0;
	return 1;
}

static const char* str_of(const cJSON* o, const char* k) {
	const cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
	return cJSON_IsString(v) && v->valuestring[0] ? v->valuestring : NULL;
}

// a relative path with no `..`, no absolute part and no symlink on the way; out is root/rel
static int rel_file(const char* root, const char* rel, char* out, size_t n) {
	if (!rel || !*rel || rel[0] == '/' || strstr(rel, "..")) return 0;
	if ((size_t) snprintf(out, n, "%s/%s", root, rel) >= n) return 0;
	char cur[PATH_MAX];
	size_t rl = strlen(root);
	if (rl >= sizeof cur) return 0;
	memcpy(cur, root, rl + 1);
	const char* p = rel;
	while (*p) {
		const char* q = strchr(p, '/');
		size_t l = q ? (size_t) (q - p) : strlen(p);
		if (!l || rl + 1 + l >= sizeof cur) return 0;
		cur[rl++] = '/';
		memcpy(cur + rl, p, l);
		rl += l;
		cur[rl] = 0;
		struct stat st;
		if (lstat(cur, &st) != 0 || S_ISLNK(st.st_mode)) return 0;
		if (!q && !S_ISREG(st.st_mode)) return 0;
		p = q ? q + 1 : p + l;
	}
	return 1;
}

static int ends_with(const char* s, const char* suf) {
	size_t a = strlen(s), b = strlen(suf);
	return a >= b && !strcmp(s + a - b, suf);
}

dm_adapt_manifest* dm_adapt_manifest_new(void) {
	return calloc(1, sizeof(dm_adapt_manifest));
}

void dm_adapt_manifest_free(dm_adapt_manifest* m) {
	free(m->json);
	free(m->identity);
	m->json = m->identity = NULL;
}

static int image_ok(const char* path) {
	struct stat st;
	return stat(path, &st) == 0 && st.st_size >= 1 && (uint64_t) st.st_size <= IMAGE_MAX;
}

// a shipped module file must be Wasm and match its declared sha256
static const char* module_file(
	const char* root, const char* rel, const char* sha, char* out, size_t n
) {
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s/%s", root, rel);
	struct stat st;
	if (lstat(p, &st) != 0) return NULL;
	if (!rel_file(root, rel, out, n))
		return "a module file must be a regular file inside the output directory";
	dm_buf b = {0};
	dm_error e;
	const char* bad = NULL;
	char h[65];
	if (dm_read_file(out, &b, 512u << 20, &e) || b.n < 8 || memcmp(b.p, "\0asm\1\0\0\0", 8))
		bad = "a module file is not a WebAssembly module";
	else {
		dm_sha256_hex(b.p, b.n, h);
		if (strcmp(h, sha)) bad = "a module file does not match its sha256";
	}
	dm_buf_free(&b);
	if (bad) out[0] = 0;
	return bad;
}

static const char* parse_v1(const char* root, cJSON* j, dm_adapt_manifest* m) {
	const char* sha = str_of(j, "module_sha256");
	if (!hex64(sha)) return "module_sha256 must be 64 lowercase hex characters";
	m->nmod = 1;
	snprintf(m->mod[0].id, sizeof m->mod[0].id, "main");
	snprintf(m->mod[0].sha, sizeof m->mod[0].sha, "%s", sha);
	snprintf(m->mod[0].role, sizeof m->mod[0].role, "app");
	m->nmem = 1;
	snprintf(m->mem[0].id, sizeof m->mem[0].id, "mem0");
	const cJSON* bs = cJSON_GetObjectItemCaseSensitive(j, "boundaries");
	int nb = cJSON_IsArray(bs) ? cJSON_GetArraySize(bs) : 0;
	if (nb < 1 || nb > DM_ADAPT_MAX_BOUNDARIES) return "boundaries must hold 1 to 64 entries";
	for (int i = 0; i < nb; i++) {
		const char* f = str_of(cJSON_GetArrayItem(bs, i), "file");
		if (!f || !ends_with(f, ".mem") || !rel_file(root, f, m->b[i].path[0], DM_ADAPT_PATH) ||
			!image_ok(m->b[i].path[0]))
			return "boundary file must be a .mem image of 1 byte to 1 GiB inside the output "
				   "directory, no symlinks";
	}
	const cJSON* pr = cJSON_GetObjectItemCaseSensitive(j, "profile");
	if (pr && !cJSON_IsNull(pr)) {
		const cJSON* pb = cJSON_GetObjectItemCaseSensitive(pr, "boundary");
		int at = -1;
		for (int i = 0; cJSON_IsNumber(pb) && i < nb; i++) {
			const cJSON* seq = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(bs, i), "seq");
			if (cJSON_IsNumber(seq) && seq->valueint == pb->valueint) at = i;
		}
		if (at < 0 || !rel_file(root, str_of(pr, "file"), m->b[at].path[1], DM_ADAPT_PATH))
			return "profile must name a counters file inside the output directory and a boundary "
				   "seq";
		m->nmem = 2;
		snprintf(m->mem[1].id, sizeof m->mem[1].id, "counters");
		m->mem[1].index = -1;
		m->mem[1].kind = DM_MEM_COUNTERS;
	}
	return NULL;
}

static const char* parse_v2(const char* root, cJSON* j, dm_adapt_manifest* m) {
	const cJSON* ms = cJSON_GetObjectItemCaseSensitive(j, "modules");
	int nm = cJSON_IsArray(ms) ? cJSON_GetArraySize(ms) : 0;
	if (nm < 1 || nm > DM_ADAPT_MAX_MODULES) return "modules must hold 1 to 16 entries";
	for (int i = 0; i < nm; i++) {
		const cJSON* x = cJSON_GetArrayItem(ms, i);
		const char *id = str_of(x, "id"), *sha = str_of(x, "sha256"), *role = str_of(x, "role");
		if (!id || !name_ok(id, 48) || !hex64(sha))
			return "each module needs an id ([A-Za-z0-9._-]) and a sha256";
		for (int k = 0; k < i; k++)
			if (!strcmp(m->mod[k].id, id)) return "module ids must be unique";
		snprintf(m->mod[i].id, sizeof m->mod[i].id, "%s", id);
		snprintf(m->mod[i].sha, sizeof m->mod[i].sha, "%s", sha);
		snprintf(m->mod[i].role, sizeof m->mod[i].role, "%s", role ? role : "app");
	}
	m->nmod = nm;
	const char* top = str_of(j, "module_sha256");
	if (top && strcmp(top, m->mod[0].sha))
		return "module_sha256 must equal the first module's sha256";
	const cJSON* mems = cJSON_GetObjectItemCaseSensitive(j, "memories");
	int nmem = cJSON_IsArray(mems) ? cJSON_GetArraySize(mems) : 0;
	if (nmem < 1 || nmem > DM_ADAPT_MAX_MEMORIES) return "memories must hold 1 to 8 entries";
	int guests = 0;
	for (int i = 0; i < nmem; i++) {
		const cJSON* x = cJSON_GetArrayItem(mems, i);
		const char *id = str_of(x, "id"), *mod = str_of(x, "module"), *kind = str_of(x, "kind");
		const cJSON* idx = cJSON_GetObjectItemCaseSensitive(x, "index");
		if (!id || !name_ok(id, 48)) return "each memory needs an id ([A-Za-z0-9._-])";
		for (int k = 0; k < i; k++)
			if (!strcmp(m->mem[k].id, id)) return "memory ids must be unique";
		int owner = -1;
		for (int k = 0; mod && k < nm; k++)
			if (!strcmp(m->mod[k].id, mod)) owner = k;
		if (owner < 0) return "each memory's module must name one of the modules";
		int kd = !kind || !strcmp(kind, "guest") ? DM_MEM_GUEST
				 : !strcmp(kind, "counters")     ? DM_MEM_COUNTERS
				 : !strcmp(kind, "scaffold")     ? DM_MEM_SCAFFOLD
												 : -1;
		if (kd < 0) return "memory kind must be guest, counters or scaffold";
		snprintf(m->mem[i].id, sizeof m->mem[i].id, "%s", id);
		m->mem[i].module = owner;
		m->mem[i].index = cJSON_IsNumber(idx) ? idx->valueint : 0;
		m->mem[i].kind = kd;
		m->mem[i].shared = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(x, "shared"));
		guests += kd == DM_MEM_GUEST;
	}
	if (!guests) return "at least one memory must be a guest memory";
	m->nmem = nmem;
	const cJSON* bs = cJSON_GetObjectItemCaseSensitive(j, "boundaries");
	int nb = cJSON_IsArray(bs) ? cJSON_GetArraySize(bs) : 0;
	if (nb < 1 || nb > DM_ADAPT_MAX_BOUNDARIES) return "boundaries must hold 1 to 64 entries";
	for (int i = 0; i < nb; i++) {
		const cJSON* files = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(bs, i), "files");
		if (!cJSON_IsObject(files)) return "each boundary needs files keyed by memory id";
		int g = 0;
		for (const cJSON* f = files->child; f; f = f->next) {
			int k = -1;
			for (int q = 0; q < nmem; q++)
				if (f->string && !strcmp(m->mem[q].id, f->string)) k = q;
			if (k < 0 || !cJSON_IsString(f))
				return "a boundary file names a memory that is not declared";
			if (m->mem[k].kind == DM_MEM_SCAFFOLD) continue;
			const char* rel = f->valuestring;
			int good = rel_file(root, rel, m->b[i].path[k], DM_ADAPT_PATH);
			if (good && m->mem[k].kind == DM_MEM_GUEST)
				good = ends_with(rel, ".mem") && image_ok(m->b[i].path[k]);
			if (!good) {
				m->b[i].path[k][0] = 0;
				return "a boundary file must be inside the output directory (guest images: .mem, 1 "
					   "byte to 1 GiB)";
			}
			g += m->mem[k].kind == DM_MEM_GUEST;
		}
		if (!g) return "each boundary needs at least one guest memory image";
	}
	const cJSON* pr = cJSON_GetObjectItemCaseSensitive(j, "profile");
	const cJSON* ns = pr ? cJSON_GetObjectItemCaseSensitive(pr, "nsites") : NULL;
	if (cJSON_IsNumber(ns)) m->nsites = (uint32_t) ns->valuedouble;
	return NULL;
}

int dm_adapt_manifest_load(const char* outdir, dm_adapt_manifest* m, dm_error* err) {
	memset(m, 0, sizeof *m);
	char root[PATH_MAX], path[PATH_MAX];
	if (!realpath(outdir, root)) return dm_err_set(err, DM_EINVAL, "%s: no such directory", outdir);
	snprintf(path, sizeof path, "%s/manifest.json", root);
	dm_buf b = {0};
	int rc = dm_read_file(path, &b, 4u << 20, err);
	if (rc) return rc;
	if (dm_buf_put(&b, "", 1)) {
		dm_buf_free(&b);
		return dm_err_set(err, DM_ENOMEM, "out of memory");
	}
	cJSON* j = cJSON_Parse((const char*) b.p);
	dm_buf_free(&b);
	if (!j) return dm_err_set(err, DM_EINVAL, "manifest.json is not JSON");
	const cJSON* ver = cJSON_GetObjectItemCaseSensitive(j, "version");
	const char* k[] = {"adapter", "size", "family", "domain", "provenance"};
	const char* v[5];
	const char* bad = NULL;
	int version = cJSON_IsNumber(ver) ? ver->valueint : 0;
	if (version != 1 && version != 2) bad = "version must be 1 or 2";
	for (int i = 0; !bad && i < 5; i++)
		if (!(v[i] = str_of(j, k[i])))
			bad = "adapter, size, family, domain and provenance are required";
	static const char* const prov[] = {"corpus",       "npm",       "pyodide",
									   "source-built", "benchmark", "production"};
	int prov_ok = 0;
	for (size_t i = 0; !bad && i < sizeof prov / sizeof *prov; i++)
		prov_ok |= !strcmp(v[4], prov[i]);
	if (!bad && !name_ok(v[0], 64))
		bad = "adapter id must be [A-Za-z0-9._-], at most 64 characters";
	else if (!bad && strcmp(v[1], "s") && strcmp(v[1], "m") && strcmp(v[1], "l"))
		bad = "size must be s, m or l";
	else if (!bad && !prov_ok)
		bad = "provenance is not one of the six kinds";
	else if (!bad && (strlen(v[2]) >= sizeof m->family || strlen(v[3]) >= sizeof m->domain))
		bad = "family or domain too long";
	const cJSON* host = cJSON_GetObjectItemCaseSensitive(j, "host");
	if (!bad && (!cJSON_IsObject(host) || !str_of(host, "name")))
		bad = "host must be an object with a name";
	if (!bad) bad = version == 1 ? parse_v1(root, j, m) : parse_v2(root, j, m);
	const cJSON* bs = cJSON_GetObjectItemCaseSensitive(j, "boundaries");
	int last = -1;
	for (int i = 0; !bad && i < cJSON_GetArraySize(bs); i++) {
		const cJSON* x = cJSON_GetArrayItem(bs, i);
		const cJSON* seq = cJSON_GetObjectItemCaseSensitive(x, "seq");
		const char* nm = str_of(x, "name");
		if (!cJSON_IsNumber(seq) || seq->valueint <= last ||
			seq->valuedouble != (double) seq->valueint)
			bad = "boundary seq must be an integer, strictly increasing";
		else if (!nm || !name_ok(nm, 48))
			bad = "boundary name must be [A-Za-z0-9._-], at most 48 characters";
		if (bad) break;
		dm_adapt_boundary* d = &m->b[i];
		last = d->seq = seq->valueint;
		snprintf(d->name, sizeof d->name, "%s", nm);
		const cJSON *t = cJSON_GetObjectItemCaseSensitive(x, "t_ms"),
					*o = cJSON_GetObjectItemCaseSensitive(x, "ops");
		d->t_ms = cJSON_IsNumber(t) ? t->valuedouble : 0;
		d->ops = cJSON_IsNumber(o) ? (int64_t) o->valuedouble : 0;
		m->nb = i + 1;
	}
	const cJSON* c = cJSON_GetObjectItemCaseSensitive(j, "correctness");
	const cJSON* ok = cJSON_IsObject(c) ? cJSON_GetObjectItemCaseSensitive(c, "ok") : NULL;
	if (!bad && (!cJSON_IsBool(ok) || !str_of(c, "check")))
		bad = "correctness must hold a boolean ok and a check";
	if (!bad) {
		const char *cmp = str_of(c, "compare"), *out = str_of(c, "output"),
				   *golden = str_of(c, "golden");
		const cJSON* tol = cJSON_GetObjectItemCaseSensitive(c, "tolerance");
		m->compare = !cmp                                ? DM_CMP_SELF
					 : !strcmp(cmp, "sha256")            ? DM_CMP_SHA256
					 : !strcmp(cmp, "numeric-tolerance") ? DM_CMP_NUMERIC
					 : !strcmp(cmp, "structural")        ? DM_CMP_STRUCTURAL
														 : -1;
		if (m->compare < 0)
			bad = "correctness.compare must be sha256, numeric-tolerance or structural";
		else if (out && !rel_file(root, out, m->output, sizeof m->output))
			bad = "correctness.output must be a file inside the output directory";
		else if (
			golden &&
			(golden[0] == '/' || strstr(golden, "..") || strlen(golden) >= sizeof m->golden)
		)
			bad = "correctness.golden must be a relative path inside the adapter directory";
		else if ((m->compare == DM_CMP_SHA256 || m->compare == DM_CMP_NUMERIC) && (!out || !golden))
			bad = "a sha256 or numeric-tolerance check needs correctness.output and "
				  "correctness.golden";
		else {
			if (golden) snprintf(m->golden, sizeof m->golden, "%s", golden);
			m->tolerance = cJSON_IsNumber(tol) && tol->valuedouble >= 0 ? tol->valuedouble : 0;
		}
	}
	const cJSON* met = cJSON_GetObjectItemCaseSensitive(j, "metrics");
	if (!bad && !cJSON_IsObject(met)) bad = "metrics must be an object";
	for (int i = 0; !bad && i < m->nmod; i++) {
		char rel[80];
		if (i == 0) {
			bad = module_file(
				root, "module.wasm", m->mod[0].sha, m->mod[0].file, sizeof m->mod[0].file
			);
			if (bad || m->mod[0].file[0]) continue;
		}
		snprintf(rel, sizeof rel, "modules/%s.wasm", m->mod[i].id);
		bad = module_file(root, rel, m->mod[i].sha, m->mod[i].file, sizeof m->mod[i].file);
	}
	if (!bad) {
		snprintf(m->adapter, sizeof m->adapter, "%s", v[0]);
		snprintf(m->size, sizeof m->size, "%s", v[1]);
		snprintf(m->family, sizeof m->family, "%s", v[2]);
		snprintf(m->domain, sizeof m->domain, "%s", v[3]);
		snprintf(m->provenance, sizeof m->provenance, "%s", v[4]);
		snprintf(m->host, sizeof m->host, "%s", str_of(host, "name"));
		snprintf(m->check, sizeof m->check, "%s", str_of(c, "check"));
		m->ok = cJSON_IsTrue(ok);
		m->version = version;
		const cJSON* idn = cJSON_GetObjectItemCaseSensitive(j, "identity");
		m->identity = cJSON_IsObject(idn) ? cJSON_PrintUnformatted(idn) : strdup("{}");
		cJSON* keep = cJSON_CreateObject();
		cJSON_AddItemToObject(keep, "metrics", cJSON_Duplicate(met, 1));
		cJSON_AddItemToObject(keep, "correctness", cJSON_Duplicate(c, 1));
		cJSON_AddItemToObject(keep, "host", cJSON_Duplicate(host, 1));
		if (cJSON_IsObject(idn)) cJSON_AddItemToObject(keep, "identity", cJSON_Duplicate(idn, 1));
		cJSON* mods = cJSON_AddArrayToObject(keep, "modules");
		for (int i = 0; i < m->nmod; i++) {
			cJSON* o = cJSON_CreateObject();
			cJSON_AddStringToObject(o, "id", m->mod[i].id);
			cJSON_AddStringToObject(o, "sha256", m->mod[i].sha);
			cJSON_AddStringToObject(o, "role", m->mod[i].role);
			cJSON_AddItemToArray(mods, o);
		}
		m->json = cJSON_PrintUnformatted(keep);
		cJSON_Delete(keep);
		rc = m->json && m->identity ? DM_OK : dm_err_set(err, DM_ENOMEM, "out of memory");
	}
	else {
		rc = dm_err_set(err, DM_EINVAL, "manifest: %s", bad);
	}
	cJSON_Delete(j);
	return rc;
}

// #endregion

// #region checks and quality

static int read_numbers(const char* path, double** out, int* n) {
	dm_buf b = {0};
	dm_error e;
	*out = NULL;
	*n = 0;
	if (dm_read_file(path, &b, 64u << 20, &e) || dm_buf_put(&b, "", 1)) {
		dm_buf_free(&b);
		return -1;
	}
	cJSON* j = cJSON_Parse((const char*) b.p);
	dm_buf_free(&b);
	int k = cJSON_IsArray(j) ? cJSON_GetArraySize(j) : -1;
	if (k < 0) {
		cJSON_Delete(j);
		return -1;
	}
	*out = calloc((size_t) (k ? k : 1), sizeof **out);
	int i = 0;
	for (const cJSON* x = j->child; x && *out; x = x->next, i++) {
		if (!cJSON_IsNumber(x)) {
			free(*out);
			*out = NULL;
			break;
		}
		(*out)[i] = x->valuedouble;
	}
	cJSON_Delete(j);
	if (!*out) return -1;
	*n = k;
	return 0;
}

int dm_adapt_verify(const dm_adapt_manifest* m, const char* adapters_dir, char* why, size_t n) {
	snprintf(why, n, "self-reported");
	if (m->compare != DM_CMP_SHA256 && m->compare != DM_CMP_NUMERIC) {
		if (m->compare == DM_CMP_STRUCTURAL) snprintf(why, n, "structural check, not recomputed");
		return 0;
	}
	char aroot[PATH_MAX], gpath[PATH_MAX];
	snprintf(aroot, sizeof aroot, "%s/%s", adapters_dir, m->adapter);
	if (!rel_file(aroot, m->golden, gpath, sizeof gpath)) {
		snprintf(why, n, "golden file %s is missing from the adapter", m->golden);
		return -1;
	}
	if (m->compare == DM_CMP_SHA256) {
		dm_buf o = {0}, g = {0};
		dm_error e;
		char h[65], want[65] = "";
		int rc = -1;
		if (!dm_read_file(m->output, &o, (size_t) 1 << 30, &e) &&
			!dm_read_file(gpath, &g, 4096, &e)) {
			dm_sha256_hex(o.p, o.n, h);
			size_t i = 0;
			while (i < g.n && (g.p[i] == ' ' || g.p[i] == '\n' || g.p[i] == '\t' || g.p[i] == '\r'))
				i++;
			if (g.n - i >= 64) memcpy(want, g.p + i, 64);
			rc = hex64(want) && !strcmp(h, want) ? 1 : -1;
			snprintf(
				why, n,
				rc == 1 ? "output sha256 matches the golden file"
						: "output sha256 differs from the golden file"
			);
		}
		else
			snprintf(why, n, "cannot read the output or the golden file");
		dm_buf_free(&o);
		dm_buf_free(&g);
		return rc;
	}
	double *a = NULL, *b = NULL;
	int na = 0, nb = 0, rc = -1;
	if (read_numbers(m->output, &a, &na) || read_numbers(gpath, &b, &nb) || na != nb) {
		snprintf(why, n, "output and golden are not number arrays of one length");
	}
	else {
		rc = 1;
		for (int i = 0; i < na && rc == 1; i++)
			if (fabs(a[i] - b[i]) > m->tolerance * fmax(1.0, fabs(b[i]))) rc = -1;
		snprintf(
			why, n,
			rc == 1 ? "output within tolerance of the golden file" : "output outside tolerance"
		);
	}
	free(a);
	free(b);
	return rc;
}

int dm_adapt_q(int ok, int verified, uint32_t pages_changed, uint32_t q2_pages, int* sem) {
	*sem = ok && verified == 1 ? 1 : ok && verified == 0 ? 2 : 0;
	if (*sem == 1 && pages_changed >= q2_pages) return 4;
	return pages_changed >= q2_pages || *sem ? 2 : 1;
}

// #endregion

// #region ingestion

static int64_t adapter_source_item(dm_db* db, const char* adapter) {
	dm_db_run(
		db,
		"INSERT OR IGNORE INTO sources(id, kind, tier, spec, status) VALUES('adapters', 'local', "
		"1, '{}',"
		" 'done')",
		""
	);
	char url[160];
	snprintf(url, sizeof url, "adapter://%s", adapter);
	dm_db_run(
		db,
		"INSERT OR IGNORE INTO items(source, url, expect_size, hint, status) "
		"VALUES('adapters',?,-1,'wasm',"
		"'done')",
		"s", url
	);
	return dm_db_i64(db, 0, "SELECT id FROM items WHERE url=?", "s", url);
}

// a module the corpus lacks goes into the bin store as a new binary of the adapter's domain
static int64_t register_module(
	dm_db* db, const dm_adapt_manifest* m, const dm_adapt_module* mod, dm_error* err
) {
	char path[PATH_MAX], dir[PATH_MAX];
	dm_buf b = {0};
	if (dm_read_file(mod->file, &b, 512u << 20, err)) return -1;
	dm_bin_path(path, sizeof path, mod->sha);
	snprintf(dir, sizeof dir, "%s/bin/%.2s", dm_spool_root(), mod->sha);
	if (access(path, R_OK) != 0 && (dm_mkdir_p(dir, err) || dm_write_file(path, b.p, b.n, err))) {
		dm_buf_free(&b);
		return -1;
	}
	int64_t item = adapter_source_item(db, m->adapter);
	dm_db_run(
		db,
		"INSERT OR IGNORE INTO binaries(sha256, size, first_item, domain, path, validation, split, "
		"stage, status,"
		" runnable, parse_ok) VALUES(?,?,?,?,?,?,?,'static','pending',0,1)",
		"sllssii", mod->sha, (int64_t) b.n, item, m->domain, path,
		!strcmp(m->provenance, "production"), dm_split_of_sha(mod->sha)
	);
	dm_buf_free(&b);
	int64_t bid = dm_db_i64(db, 0, "SELECT id FROM binaries WHERE sha256=?", "s", mod->sha);
	if (!bid) {
		dm_err_set(err, DM_EIO, "cannot record module %s", mod->sha);
		return -1;
	}
	dm_spool_register(db, path, "binary", bid, NULL);
	dm_db_run(
		db, "INSERT OR IGNORE INTO binary_sources(binary, item) VALUES(?,?)", "ll", bid, item
	);
	dm_job_enqueue(db, "static", bid);
	return bid;
}

static int is_snapshot(const dm_adapt_manifest* m, const char* p) {
	for (int i = 0; i < m->nb; i++)
		for (int k = 0; k < m->nmem; k++)
			if (m->mem[k].kind == DM_MEM_GUEST && !strcmp(m->b[i].path[k], p)) return 1;
	return 0;
}

int dm_adapt_keep_log(
	const char* log, const char* adapter, const char* size, int profile, char* kept, size_t n,
	dm_error* err
) {
	char kd[PATH_MAX];
	snprintf(kd, sizeof kd, "%s/keep/adapt/failed", dm_root());
	snprintf(kept, n, "%s/%s-%s%s.log", kd, adapter, size, profile ? "-profile" : "");
	int fd = open(log, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return dm_err_set(err, DM_EIO, "open %s: %s", log, strerror(errno));
	struct stat st;
	off_t from =
		fstat(fd, &st) == 0 && st.st_size > DM_ADAPT_LOG_TAIL ? st.st_size - DM_ADAPT_LOG_TAIL : 0;
	char* b = malloc(DM_ADAPT_LOG_TAIL);
	ssize_t got = b ? pread(fd, b, DM_ADAPT_LOG_TAIL, from) : -1;
	close(fd);
	int rc = got < 0 ? dm_err_set(err, DM_EIO, "read %s", log) : dm_mkdir_p(kd, err);
	if (!rc) rc = dm_write_file(kept, b, (size_t) got, err);
	free(b);
	return rc;
}

static void scratch_rest(dm_db* db, const char* dir, int64_t wid, const dm_adapt_manifest* m) {
	DIR* d = opendir(dir);
	if (!d) return;
	struct dirent* de;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.') continue;
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
		struct stat st;
		if (lstat(p, &st) != 0) continue;
		if (S_ISDIR(st.st_mode)) {
			scratch_rest(db, p, wid, m);
			dm_spool_register_dir(db, p, "adapt-out", wid, NULL);
			continue;
		}
		if (!S_ISREG(st.st_mode) || (m && is_snapshot(m, p))) continue;
		dm_spool_register(db, p, "adapt-out", wid, NULL);
	}
	closedir(d);
	dm_db_run(
		db,
		"UPDATE spool_files SET uploaded=1, r2_key='none:adapt-scratch', md5='none'"
		" WHERE owner_kind='adapt-out' AND owner_id=? AND uploaded=0 AND reaped=0",
		"l", wid
	);
}

static int profile_out(
	dm_db* db, const dm_adapt_manifest* m, int64_t bid, int64_t wid, const char* mem0_path,
	const char* counters_path, dm_error* err
) {
	dm_buf mod = {0}, js = {0}, classes = {0};
	dm_mem m0 = {0}, cm = {0}, img = {0};
	dm_static* st = NULL;
	dm_alloc_map amap;
	memset(&amap, 0, sizeof amap);
	int have_img = 0, have_map = 0;
	// the bin-store copy may be reaped; dm_binary_load restores it from its R2 pack
	int rc = dm_binary_load(db, bid, &mod, err);
	if (!rc) rc = dm_snapshot_load(mem0_path, &m0, err);
	if (!rc) rc = dm_raw_image_load(counters_path, &cm, err);
	if (!rc) {
		dm_error e;
		if (dm_static_analyze(mod.p, mod.n, &st, &e) == DM_OK) {
			have_img = dm_static_init_image(mod.p, mod.n, st, &img, &e) == DM_OK;
			have_map = dm_alloc_recognize_snapshot(mem0_path, &m0, st, &amap, &e) == DM_OK;
		}
		char input[160];
		snprintf(input, sizeof input, "adapt:%s/%s", m->adapter, m->size);
		int64_t family =
			dm_db_i64(db, 0, "SELECT COALESCE(family,0) FROM binaries WHERE id=?", "l", bid);
		dm_m13_profile_in pin = {
			.bin_id = (uint64_t) bid,
			.family = (uint32_t) family,
			.wfamily = m->family,
			.input = input,
			.fuel = 0,
			.mem0 = &m0,
			.counters = &cm,
			.module_img = have_img ? &img : NULL,
			.live = have_map ? &amap : NULL,
			.nsites = m->nsites,
			.skipped_sites = 0,
			.classes = &classes
		};
		rc = dm_m13_profile(&pin, &js, err);
	}
	if (!rc) {
		char pd[PATH_MAX], pp[PATH_MAX];
		snprintf(pd, sizeof pd, "%s/keep/m13/profile", dm_root());
		snprintf(pp, sizeof pp, "%s/adapt-%s-%s.json", pd, m->adapter, m->size);
		rc = dm_mkdir_p(pd, err);
		if (!rc) rc = dm_write_file(pp, js.p, js.n, err);
	}
	// the simulator's per-page classes for this workload (derived m13 simulate <w> --classes ...)
	if (!rc && classes.n) {
		char cd[PATH_MAX], cp[PATH_MAX];
		snprintf(cd, sizeof cd, "%s/keep/m13/classes", dm_root());
		snprintf(cp, sizeof cp, "%s/w%lld.bin", cd, (long long) wid);
		rc = dm_mkdir_p(cd, err);
		if (!rc) rc = dm_write_file(cp, classes.p, classes.n, err);
	}
	dm_buf_free(&classes);
	if (have_map) dm_alloc_map_free(&amap);
	if (have_img) dm_mem_free(&img);
	dm_mem_free(&m0);
	dm_mem_free(&cm);
	if (st) dm_static_free(st);
	dm_buf_free(&mod);
	dm_buf_free(&js);
	return rc;
}

// final and maximum pages changed against the memory's first image, and its peak size in pages
static int memory_metrics(
	const dm_adapt_manifest* m, int k, uint32_t* final, uint32_t* maxc, uint32_t* peak,
	dm_error* err
) {
	*final = *maxc = *peak = 0;
	int first = -1, last = -1;
	for (int i = 0; i < m->nb; i++)
		if (m->b[i].path[k][0]) {
			if (first < 0) first = i;
			last = i;
		}
	if (first < 0) return DM_OK;
	dm_mem a = {0};
	int rc = dm_snapshot_load(m->b[first].path[k], &a, err);
	for (int i = first; !rc && i <= last; i++) {
		if (!m->b[i].path[k][0]) continue;
		struct stat st;
		if (stat(m->b[i].path[k], &st) == 0) {
			uint32_t pg = (uint32_t) (((uint64_t) st.st_size + 65535u) / 65536u);
			if (pg > *peak) *peak = pg;
		}
		if (i == first) continue;
		dm_mem b = {0};
		rc = dm_snapshot_load(m->b[i].path[k], &b, err);
		if (rc) break;
		uint32_t c = dm_dyn_pages_changed(&b, &a);
		if (c > *maxc) *maxc = c;
		if (i == last) *final = c;
		dm_mem_free(&b);
	}
	dm_mem_free(&a);
	return rc;
}

static void keep_counters(const dm_adapt_manifest* m, int64_t wid, int k) {
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s/keep/m13/counters/w%lld", dm_root(), (long long) wid);
	dm_error e;
	if (dm_mkdir_p(dir, &e)) return;
	for (int i = 0; i < m->nb; i++) {
		if (!m->b[i].path[k][0]) continue;
		dm_buf b = {0};
		char to[PATH_MAX];
		snprintf(to, sizeof to, "%s/%04d-%s-%s.bin", dir, m->b[i].seq, m->b[i].name, m->mem[k].id);
		if (!dm_read_file(m->b[i].path[k], &b, COUNTERS_MAX, &e)) dm_write_file(to, b.p, b.n, &e);
		dm_buf_free(&b);
	}
}

int dm_adapt_ingest(
	dm_db* db, const char* outdir, int run, int64_t ajob, dm_adapt_result* r, dm_error* err
) {
	memset(r, 0, sizeof *r);
	char dir[PATH_MAX];
	if (!realpath(outdir, dir) || !dm_path_inside(dm_spool_root(), dir))
		return dm_err_set(err, DM_EREFUSE, "%s is not inside the spool", outdir);
	dm_adapt_manifest* m = dm_adapt_manifest_new();
	if (!m) return dm_err_set(err, DM_ENOMEM, "out of memory");
	int rc = dm_adapt_manifest_load(dir, m, err);
	if (!rc && ajob > 0) {
		char want[160] = "", got[160];
		dm_db_str(
			db, want, sizeof want, "SELECT adapter || '/' || size FROM adapt_jobs WHERE id=?", "l",
			ajob
		);
		snprintf(got, sizeof got, "%s/%s", m->adapter, m->size);
		if (strcmp(want, got))
			rc = dm_err_set(err, DM_EINVAL, "manifest is for %s, the job is %s", got, want);
	}
	int64_t bid[DM_ADAPT_MAX_MODULES] = {0};
	for (int i = 0; !rc && i < m->nmod; i++) {
		bid[i] = dm_db_i64(db, 0, "SELECT id FROM binaries WHERE sha256=?", "s", m->mod[i].sha);
		if (!bid[i] && m->mod[i].file[0]) bid[i] = register_module(db, m, &m->mod[i], err);
		if (bid[i] < 0)
			rc = err->code ? err->code : DM_EIO;
		else if (!bid[i] && i == 0)
			rc = dm_err_set(
				err, DM_EINVAL, "module %s is not in the corpus and the run shipped no module.wasm",
				m->mod[0].sha
			);
	}
	for (int k = 0; !rc && k < m->nmem; k++)
		if (m->mem[k].kind == DM_MEM_GUEST && !bid[m->mem[k].module])
			rc = dm_err_set(
				err, DM_EINVAL,
				"memory %s belongs to module %s, which is neither in the corpus nor shipped",
				m->mem[k].id, m->mod[m->mem[k].module].id
			);
	for (int k = 0; !rc && k < m->nmem; k++) {
		if (m->mem[k].kind != DM_MEM_GUEST) continue;
		uint32_t f, mx, pk;
		rc = memory_metrics(m, k, &f, &mx, &pk, err);
		if (f > r->pages_changed) r->pages_changed = f;
		if (mx > r->max_changed) r->max_changed = mx;
		if (pk > r->peak_pages) r->peak_pages = pk;
	}
	if (rc) {
		dm_adapt_manifest_free(m);
		free(m);
		return rc;
	}
	char adir[PATH_MAX], why[160];
	dm_path(adir, sizeof adir, "adapters");
	r->verified = dm_adapt_verify(m, adir, why, sizeof why);
	int ok = m->ok && r->verified != -1;
	dm_qcfg qc;
	dm_qcfg_load(db, &qc);
	r->q = dm_adapt_q(ok, r->verified, r->pages_changed, qc.q2_pages, &r->sem);
	r->binary = bid[0];
	char input[160];
	snprintf(input, sizeof input, "adapt:%s/%s", m->adapter, m->size);
	double wall = m->b[m->nb - 1].t_ms / 1000.0;
	dm_db_run(
		db,
		"INSERT INTO runs_dyn(binary, input, run, exited, exit_status, nsnaps, wall_s, json, "
		"pages_changed, q, sem)"
		" VALUES(?,?,?,1,?,?,?,?,?,?,?)",
		"lsiiidslii", bid[0], input, run, ok ? 0 : 1, m->nb, wall, m->json,
		(int64_t) r->pages_changed, r->q, r->sem
	);
	r->run_dyn = dm_db_last_id(db);
	int has_counters = 0;
	for (int k = 0; k < m->nmem; k++) has_counters |= m->mem[k].kind == DM_MEM_COUNTERS;
	dm_db_run(
		db,
		"INSERT INTO workloads(adapter, size, profile, run_dyn, binary, wfamily, domain, "
		"provenance, host, ok, q,"
		" boundaries, pages_changed, metrics, at, verified, verify_note, max_changed, peak_pages, "
		"identity)"
		" VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
		"ssillssssiiilslislls", m->adapter, m->size, has_counters, r->run_dyn, bid[0], m->family,
		m->domain, m->provenance, m->host, ok, r->q, m->nb, (int64_t) r->pages_changed, m->json,
		dm_now(), r->verified, why, (int64_t) r->max_changed, (int64_t) r->peak_pages, m->identity
	);
	r->workload = dm_db_last_id(db);
	// the project's own workloads are the validation group: their rows go to rows-validation and
	// are never trained on, whatever tier the run reaches
	int val = !strcmp(m->provenance, "production");
	for (int k = 0; k < m->nmem; k++) {
		if (m->mem[k].kind != DM_MEM_GUEST) continue;
		int64_t prev = 0, owner = bid[m->mem[k].module];
		for (int i = 0; i < m->nb; i++) {
			if (!m->b[i].path[k][0]) continue;
			dm_db_run(
				db,
				"INSERT INTO snapshots(binary, run_dyn, ladder, fuel, mem_limit, parent, path, "
				"status, validation)"
				" VALUES(?,?,?,0,0,?,?,'pending',?)",
				"llilsi", owner, r->run_dyn, DM_LADDER_ADAPT, prev, m->b[i].path[k], val
			);
			int64_t sid = dm_db_last_id(db);
			dm_error e;
			if (dm_spool_register(db, m->b[i].path[k], "snapshot", sid, &e))
				dm_log(DM_LOG_WARN, "adapt %s: register %s: %s", input, m->b[i].path[k], e.msg);
			dm_job_enqueue(db, "price", sid);
			prev = sid;
			r->nsnaps++;
		}
	}
	for (int k = 0; k < m->nmem; k++) {
		if (m->mem[k].kind != DM_MEM_COUNTERS) continue;
		keep_counters(m, r->workload, k);
		int at = -1, g = -1;
		for (int i = 0; i < m->nb; i++)
			if (m->b[i].path[k][0]) at = i;
		for (int q = 0; at >= 0 && q < m->nmem && g < 0; q++)
			if (m->mem[q].kind == DM_MEM_GUEST && m->b[at].path[q][0] &&
				(m->mem[q].module == m->mem[k].module || q == m->nmem - 1))
				g = q;
		for (int q = 0; at >= 0 && g < 0 && q < m->nmem; q++)
			if (m->mem[q].kind == DM_MEM_GUEST && m->b[at].path[q][0]) g = q;
		dm_error pe;
		if (at >= 0 && g >= 0 &&
			profile_out(
				db, m, bid[m->mem[g].module], r->workload, m->b[at].path[g], m->b[at].path[k], &pe
			))
			dm_log(DM_LOG_WARN, "adapt %s: profile not written: %s", input, pe.msg);
	}
	char kd[PATH_MAX], kp[PATH_MAX], mp[PATH_MAX];
	snprintf(kd, sizeof kd, "%s/keep/adapt", dm_root());
	snprintf(kp, sizeof kp, "%s/%s-%s-%lld.json", kd, m->adapter, m->size, (long long) r->workload);
	snprintf(mp, sizeof mp, "%s/manifest.json", dir);
	dm_buf mb = {0};
	dm_error ke;
	if (dm_mkdir_p(kd, &ke) || dm_read_file(mp, &mb, 4u << 20, &ke) ||
		dm_write_file(kp, mb.p, mb.n, &ke))
		dm_log(DM_LOG_WARN, "adapt %s: manifest not kept: %s", input, ke.msg);
	dm_buf_free(&mb);
	scratch_rest(db, dir, r->workload, m);
	dm_spool_register_dir(db, dir, "adapt-out", r->workload, NULL);
	dm_q_update_binary(db, bid[0]);
	dm_adapt_manifest_free(m);
	free(m);
	dm_adapt_reprioritize(db);
	return DM_OK;
}

// #endregion

// #region registry

int dm_adapt_sync(dm_db* db, const char* dir, int* nadapters, int* njobs, dm_error* err) {
	*nadapters = *njobs = 0;
	DIR* d = opendir(dir);
	if (!d) return dm_err_set(err, DM_EIO, "cannot open %s", dir);
	struct dirent* de;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.' || de->d_name[0] == '_' || !name_ok(de->d_name, 64)) continue;
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/%s/adapter.json", dir, de->d_name);
		dm_buf b = {0};
		dm_error e;
		if (dm_read_file(p, &b, 1u << 20, &e) || dm_buf_put(&b, "", 1)) {
			dm_buf_free(&b);
			continue;
		}
		cJSON* j = cJSON_Parse((const char*) b.p);
		dm_buf_free(&b);
		const char* id = j ? str_of(j, "id") : NULL;
		const cJSON* sizes = j ? cJSON_GetObjectItemCaseSensitive(j, "sizes") : NULL;
		if (!id || strcmp(id, de->d_name) || !cJSON_IsObject(sizes)) {
			dm_log(DM_LOG_WARN, "adapt sync: %s has no matching id or sizes; skipped", p);
			cJSON_Delete(j);
			continue;
		}
		// browser and deployed-Worker adapters run outside the daemon's sandbox and are ingested by
		// hand
		const char* runner = str_of(j, "runner");
		int manual = runner && strcmp(runner, "sandbox");
		char* txt = cJSON_PrintUnformatted(j);
		dm_db_run(
			db,
			"INSERT INTO adapters(id, json, updated) VALUES(?,?,?) ON CONFLICT(id) DO UPDATE SET"
			" json=excluded.json, updated=excluded.updated",
			"ssl", id, txt, dm_now()
		);
		free(txt);
		(*nadapters)++;
		if (!manual && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "hydrate"))) {
			dm_db_run(db, "INSERT OR IGNORE INTO hydrate(adapter) VALUES(?)", "s", id);
			int64_t h = dm_db_i64(db, 0, "SELECT id FROM hydrate WHERE adapter=?", "s", id);
			if (h && dm_db_i64(
						 db, 0, "SELECT count(*) FROM jobs WHERE stage='hydrate' AND ref=?", "l", h
					 ) == 0) {
				dm_job_enqueue(db, "hydrate", h);
				(*njobs)++;
			}
		}
		const char* smallest = NULL;
		static const char* const order[] = {"s", "m", "l"};
		for (int i = 0; !manual && i < 3; i++) {
			if (!cJSON_GetObjectItemCaseSensitive(sizes, order[i])) continue;
			if (!smallest) smallest = order[i];
			dm_db_run(
				db, "INSERT OR IGNORE INTO adapt_jobs(adapter, size, profile) VALUES(?,?,0)", "ss",
				id, order[i]
			);
			int64_t aj = dm_db_i64(
				db, 0, "SELECT id FROM adapt_jobs WHERE adapter=? AND size=? AND profile=0", "ss",
				id, order[i]
			);
			if (aj && dm_db_i64(
						  db, 0, "SELECT count(*) FROM jobs WHERE stage='adapt' AND ref=?", "l", aj
					  ) == 0) {
				dm_job_enqueue(db, "adapt", aj);
				(*njobs)++;
			}
		}
		// "profile": true instruments the smallest size; "all" every size (the working set by input
		// size)
		const cJSON* pf = cJSON_GetObjectItemCaseSensitive(j, "profile");
		int pall = cJSON_IsString(pf) && !strcmp(pf->valuestring, "all");
		for (int i = 0; smallest && (pall || cJSON_IsTrue(pf)) && i < 3; i++) {
			if (!cJSON_GetObjectItemCaseSensitive(sizes, order[i]) ||
				(!pall && strcmp(order[i], smallest)))
				continue;
			dm_db_run(
				db, "INSERT OR IGNORE INTO adapt_jobs(adapter, size, profile) VALUES(?,?,1)", "ss",
				id, order[i]
			);
			int64_t aj = dm_db_i64(
				db, 0, "SELECT id FROM adapt_jobs WHERE adapter=? AND size=? AND profile=1", "ss",
				id, order[i]
			);
			if (aj && dm_db_i64(
						  db, 0, "SELECT count(*) FROM jobs WHERE stage='adapt' AND ref=?", "l", aj
					  ) == 0) {
				dm_job_enqueue(db, "adapt", aj);
				(*njobs)++;
			}
		}
		cJSON_Delete(j);
	}
	closedir(d);
	dm_adapt_reprioritize(db);
	return DM_OK;
}

typedef struct {
	dm_db* db;
	char (*id)[65];
	double* prio;
	int n, cap;
} prio_list;

static int prio_cb(void* u, sqlite3_stmt* st) {
	prio_list* l = u;
	if (l->n == l->cap) return 1;
	const char* id = (const char*) sqlite3_column_text(st, 0);
	const char* js = (const char*) sqlite3_column_text(st, 1);
	cJSON* j = js ? cJSON_Parse(js) : NULL;
	const char *domain = j ? str_of(j, "domain") : NULL, *family = j ? str_of(j, "family") : NULL;
	int dlow = domain && dm_db_i64(
							 l->db, 0,
							 "SELECT count(DISTINCT wfamily) FROM workloads WHERE domain=? AND ok=1"
							 " AND q>=4",
							 "s", domain
						 ) < 5;
	int fnew = family &&
			   dm_db_i64(
				   l->db, 0, "SELECT count(*) FROM workloads WHERE wfamily=? AND ok=1", "s", family
			   ) == 0;
	const cJSON* eq = j ? cJSON_GetObjectItemCaseSensitive(j, "expected_q") : NULL;
	double q = cJSON_IsNumber(eq) ? eq->valuedouble / 4.0 : 0.5;
	double a = j && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "profile")) ? 1 : 0;
	// cost of the smallest size; an adapter without estimates counts as a minute and 100 MB
	double t = 60, s = 100;
	const cJSON* sizes = j ? cJSON_GetObjectItemCaseSensitive(j, "sizes") : NULL;
	const cJSON* sz = sizes ? sizes->child : NULL;
	if (sz) {
		const cJSON *es = cJSON_GetObjectItemCaseSensitive(sz, "est_s"),
					*em = cJSON_GetObjectItemCaseSensitive(sz, "est_mb");
		if (cJSON_IsNumber(es) && es->valuedouble > 0) t = es->valuedouble;
		if (cJSON_IsNumber(em) && em->valuedouble >= 0) s = em->valuedouble;
	}
	snprintf(l->id[l->n], sizeof l->id[0], "%s", id ? id : "");
	l->prio[l->n++] = (4.0 * dlow + 3.0 * fnew + q + a) / (t + 0.1 * s);
	cJSON_Delete(j);
	return 0;
}

void dm_adapt_reprioritize(dm_db* db) {
	enum
	{
		CAP = 4096
	};
	prio_list l = {db, calloc(CAP, sizeof *l.id), calloc(CAP, sizeof *l.prio), 0, CAP};
	if (l.id && l.prio) {
		dm_db_each(db, "SELECT id, json FROM adapters ORDER BY id", "", prio_cb, &l);
		for (int i = 0; i < l.n; i++)
			dm_db_run(db, "UPDATE adapters SET prio=? WHERE id=?", "ds", l.prio[i], l.id[i]);
	}
	free(l.id);
	free(l.prio);
}

// #endregion

// #region stage

int dm_adapt_argv(
	const char* root, const char* id, const char* size, const char* out, const char* profile_module,
	const char* name, int rootless, char** argv, int cap, char* buf, size_t bufn
) {
	int n = 0;
	size_t used = 0;
#define ADD(...)                                                                                   \
	do {                                                                                           \
		if (n >= cap - 1) return 0;                                                                \
		int w = snprintf(buf + used, bufn - used, __VA_ARGS__);                                    \
		if (w < 0 || (size_t) w >= bufn - used) return 0;                                          \
		argv[n++] = buf + used;                                                                    \
		used += (size_t) w + 1;                                                                    \
	} while (0)
	ADD("docker");
	ADD("run");
	ADD("--rm");
	ADD("--name");
	ADD("%s", name);
	ADD("--network");
	ADD("none");
	ADD("--read-only");
	ADD("--tmpfs");
	ADD("/tmp:size=1g");
	// /tmp is noexec; package .bin shims and test runners need an executable scratch dir
	ADD("--tmpfs");
	ADD("/work:size=1g,exec");
	ADD("--memory");
	ADD("4g");
	ADD("--cpus");
	ADD("2");
	ADD("--pids-limit");
	ADD("256");
	ADD("--security-opt");
	ADD("no-new-privileges");
	ADD("--cap-drop");
	ADD("ALL");
	if (!rootless) {
		ADD("-u");
		ADD("%d:%d", (int) getuid(), (int) getgid());
	}
	ADD("-e");
	ADD("HOME=/tmp");
	ADD("-e");
	ADD("FOLIO_SIZE=%s", size);
	ADD("-e");
	ADD("FOLIO_OUT=/out");
	ADD("-e");
	ADD("PATH=/opt/folio/node/bin:/opt/folio/bun/bin:/opt/folio/wasmtime/bin:/opt/folio/workerd/"
		"bin:/usr/bin:/bin");
	ADD("-e");
	ADD("FOLIO_PYODIDE=/opt/folio/pyodide");
	ADD("-v");
	ADD("%s/adapters:/a:ro", root);
	ADD("-v");
	ADD("%s/adapters-data:/d:ro", root);
	ADD("-v");
	ADD("%s/runtimes:/opt/folio:ro", root);
	ADD("-v");
	ADD("/usr/lib/x86_64-linux-gnu/libatomic.so.1:/usr/lib/x86_64-linux-gnu/libatomic.so.1:ro");
	ADD("-v");
	ADD("%s:/out", out);
	if (profile_module) {
		ADD("-v");
		ADD("%s:/p/module.wasm:ro", profile_module);
		ADD("-e");
		ADD("FOLIO_PROFILE_MODULE=/p/module.wasm");
	}
	ADD("ubuntu:24.04");
	ADD("/a/%s/run", id);
	ADD("--size");
	ADD("%s", size);
	ADD("--out");
	ADD("/out");
#undef ADD
	argv[n] = NULL;
	return n;
}

static double mono_s(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double) t.tv_sec + (double) t.tv_nsec * 1e-9;
}

int dm_hydrate_run(dm_sched* s, dm_db* db, dm_job* j, dm_error* err) {
	(void) s;
	char id[128];
	if (dm_db_str(db, id, sizeof id, "SELECT adapter FROM hydrate WHERE id=?", "l", j->ref) ||
		!name_ok(id, 64))
		return dm_err_set(
			err, DM_EINVAL, "hydrate row %lld has no valid adapter", (long long) j->ref
		);
	char script[PATH_MAX], kd[PATH_MAX], stp[PATH_MAX], logp[PATH_MAX];
	dm_path(script, sizeof script, "adapters/tools/hydrate.sh");
	snprintf(kd, sizeof kd, "%s/keep/hydrate", dm_root());
	snprintf(stp, sizeof stp, "%s/%s.json", kd, id);
	snprintf(logp, sizeof logp, "%s/%s.log", kd, id);
	int rc = dm_mkdir_p(kd, err);
	if (rc) return rc;
	unlink(stp);
	char* argv[] = {"sh", script, id, stp, NULL};
	dm_run_opts o = {.argv = argv, .stdout_path = logp, .timeout_ms = DM_HYDRATE_TIMEOUT_S * 1000};
	int status = 0;
	dm_error re = {0};
	int rr = dm_run_argv(&o, &status, &re);
	dm_buf b = {0};
	cJSON* js = NULL;
	if (!dm_read_file(stp, &b, 1u << 16, &re) && !dm_buf_put(&b, "", 1))
		js = cJSON_Parse((const char*) b.p);
	dm_buf_free(&b);
	int ok = js && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(js, "ok"));
	const char* step = js ? str_of(js, "step") : NULL;
	const char* why = js ? str_of(js, "error") : NULL;
	if (!step) step = rr ? "timeout" : "no status";
	if (!why) why = rr ? re.msg : "";
	const cJSON* sec = js ? cJSON_GetObjectItemCaseSensitive(js, "seconds") : NULL;
	const cJSON* by = js ? cJSON_GetObjectItemCaseSensitive(js, "bytes") : NULL;
	if (!ok && !strcmp(step, "lock")) {
		dm_db_run(
			db, "UPDATE hydrate SET status='waiting', step='lock', at=? WHERE id=?", "ll", dm_now(),
			j->ref
		);
		cJSON_Delete(js);
		j->release_s = 600;
		return DM_OK;
	}
	dm_db_run(
		db, "UPDATE hydrate SET status=?, step=?, error=?, seconds=?, bytes=?, at=? WHERE id=?",
		"sssdlll", ok ? "ok" : "failed", step, why, cJSON_IsNumber(sec) ? sec->valuedouble : 0.0,
		(int64_t) (cJSON_IsNumber(by) ? by->valuedouble : 0), dm_now(), j->ref
	);
	if (ok)
		dm_db_run(
			db,
			"UPDATE jobs SET status='pending', error=NULL WHERE stage='adapt' AND "
			"status='discarded'"
			" AND error LIKE 'hydrate failed%' AND ref IN (SELECT id FROM adapt_jobs WHERE "
			"adapter=?)",
			"s", id
		);
	else {
		dm_db_run(
			db,
			"UPDATE jobs SET status='discarded', error='hydrate failed at ' || ? WHERE "
			"stage='adapt'"
			" AND status='pending' AND ref IN (SELECT id FROM adapt_jobs WHERE adapter=?)",
			"ss", step, id
		);
		// git asks for credentials only when the repository is gone or private, and hydrate.sh ends
		// at step "reject" for a module it cannot build (no Rust toolchain): both are refused for
		// good
		int gone = (!strcmp(step, "clone") && strstr(why, "could not read Username")) ||
				   !strcmp(step, "reject");
		rc = dm_err_set(
			err, gone ? DM_EDISCARD : DM_ESUB, "hydrate %s failed at %s: %.200s (log %s)", id, step,
			why, logp
		);
	}
	cJSON_Delete(js);
	return rc;
}

uint64_t dm_adapt_signature(const char* dir) {
	uint64_t h = 1469598103934665603ULL;
	DIR* d = opendir(dir);
	if (!d) return 0;
	struct dirent* de;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.' || de->d_name[0] == '_' || !name_ok(de->d_name, 64)) continue;
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/%s/adapter.json", dir, de->d_name);
		struct stat st;
		if (stat(p, &st) != 0) continue;
		// order-independent: readdir order is not stable, so entries combine by addition
		uint64_t e = 1469598103934665603ULL;
		for (const char* c = de->d_name; *c; c++) e = (e ^ (uint8_t) *c) * 1099511628211ULL;
		int64_t v[3] = {st.st_mtim.tv_sec, st.st_mtim.tv_nsec, st.st_size};
		for (int i = 0; i < 3; i++) e = (e ^ (uint64_t) v[i]) * 1099511628211ULL;
		h += e;
	}
	closedir(d);
	return h;
}

int dm_adapt_autosync(dm_db* db, const char* dir, int* nadapters, int* njobs, dm_error* err) {
	*nadapters = *njobs = 0;
	char want[32], have[32] = "";
	snprintf(want, sizeof want, "%016llx", (unsigned long long) dm_adapt_signature(dir));
	if (!dm_ctl_get(db, "adapt_sig", have, sizeof have) && !strcmp(have, want)) return 0;
	int rc = dm_adapt_sync(db, dir, nadapters, njobs, err);
	if (rc) return rc;
	dm_ctl_put(db, "adapt_sig", want);
	return 1;
}

int dm_adapt_claim(dm_sched* s, dm_db* db, const dm_cfg* cfg, dm_job* j) {
	(void) s;
	static double last_check;
	double now = mono_s();
	if (now - last_check >= DM_ADAPT_SYNC_S) {
		last_check = now;
		char dir[PATH_MAX];
		int na, nj;
		dm_error e;
		dm_path(dir, sizeof dir, "adapters");
		int rc = dm_adapt_autosync(db, dir, &na, &nj, &e);
		if (rc == 1)
			dm_log(DM_LOG_INFO, "adapt: adapters changed; %d registered, %d jobs enqueued", na, nj);
		else if (rc < 0)
			dm_log(DM_LOG_WARN, "adapt: auto sync failed: %s", e.msg);
	}
	// a job pended again after its hydrate failed for good would wait forever; a later ok hydrate
	// pends it again through the same 'hydrate failed' error
	dm_db_run(
		db,
		"UPDATE jobs SET status='discarded', error=(SELECT 'hydrate failed at ' || h.step || ': ' "
		"||"
		" substr(replace(coalesce(h.error, ''), char(10), ' '), 1, 160) FROM adapt_jobs aj JOIN "
		"hydrate h ON"
		" h.adapter=aj.adapter WHERE aj.id=jobs.ref) WHERE stage='adapt' AND status='pending' AND "
		"EXISTS (SELECT 1"
		" FROM adapt_jobs aj JOIN hydrate h ON h.adapter=aj.adapter WHERE aj.id=jobs.ref AND "
		"h.status='failed'"
		" AND NOT EXISTS (SELECT 1 FROM jobs hj WHERE hj.stage='hydrate' AND hj.ref=h.id AND "
		"hj.status IN"
		" ('pending', 'running')))",
		""
	);
	if (dm_db_i64(
			db, 0, "SELECT count(*) FROM jobs WHERE stage='adapt' AND status='running'", ""
		) >= (cfg->adapt_parallel > 0 ? cfg->adapt_parallel : 1))
		return 0;
	// an adapter that declares hydrate waits until its hydrate row is ok
	int rc = dm_lease_claim_ordered(
		db, "jobs", "pending",
		"stage='adapt' AND NOT EXISTS (SELECT 1 FROM adapt_jobs aj"
		" JOIN hydrate h ON h.adapter=aj.adapter WHERE aj.id=jobs.ref AND h.status<>'ok')",
		"(SELECT a.prio FROM adapt_jobs aj JOIN adapters a ON a.id=aj.adapter WHERE "
		"aj.id=jobs.ref) DESC,"
		" (SELECT aj.profile FROM adapt_jobs aj WHERE aj.id=jobs.ref), rowid",
		j->owner, DM_LEASE_TTL, &j->id
	);
	if (rc == 1) j->ref = dm_db_i64(db, 0, "SELECT ref FROM jobs WHERE id=?", "l", j->id);
	return rc;
}

int dm_adapt_run(dm_sched* s, dm_db* db, dm_job* j, dm_error* err) {
	int run = dm_sched_run_id(s);
	char adapter[65] = "", size[2] = "";
	int profile = (int) dm_db_i64(db, 0, "SELECT profile FROM adapt_jobs WHERE id=?", "l", j->ref);
	dm_db_str(
		db, adapter, sizeof adapter, "SELECT adapter FROM adapt_jobs WHERE id=?", "l", j->ref
	);
	dm_db_str(db, size, sizeof size, "SELECT size FROM adapt_jobs WHERE id=?", "l", j->ref);
	if (!name_ok(adapter, 64) || !size[0])
		return dm_err_set(err, DM_EINVAL, "adapt job %lld is unknown", (long long) j->ref);
	char* js = calloc(1, 1 << 16);
	if (!js) return dm_err_set(err, DM_ENOMEM, "out of memory");
	dm_db_str(db, js, 1 << 16, "SELECT json FROM adapters WHERE id=?", "s", adapter);
	cJSON* def = cJSON_Parse(js);
	free(js);
	double est = 60;
	const cJSON* sz =
		def ? cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(def, "sizes"), size)
			: NULL;
	const cJSON* es = sz ? cJSON_GetObjectItemCaseSensitive(sz, "est_s") : NULL;
	if (cJSON_IsNumber(es) && es->valuedouble > 0) est = es->valuedouble;
	const cJSON* mod = def ? cJSON_GetObjectItemCaseSensitive(def, "module") : NULL;
	const char* msha = mod ? str_of(mod, "sha256") : NULL;
	char sha[65] = "";
	if (msha) snprintf(sha, sizeof sha, "%s", msha);
	cJSON_Delete(def);
	int timeout = (int) fmin(est * 4 + 30, RUN_MAX_S);

	char out[PATH_MAX], pmod[PATH_MAX] = "", name[96];
	int64_t ts = dm_now();
	snprintf(
		out, sizeof out, "%s/adapt/%d/%lld-%lld", dm_spool_root(), run, (long long) j->ref,
		(long long) ts
	);
	snprintf(name, sizeof name, "folio-adapt-%lld-%lld", (long long) j->ref, (long long) ts);
	if (dm_mkdir_p(out, err)) return err->code;
	int rc = DM_OK;
	if (profile) {
		// the instrumented module is matched by sha256, so a run without one can never profile
		if (!hex64(sha))
			return dm_err_set(
				err, DM_EDISCARD, "adapter %s declares profile but no module sha256", adapter
			);
		int64_t mbid = dm_db_i64(db, 0, "SELECT id FROM binaries WHERE sha256=?", "s", sha);
		dm_buf mb = {0}, ins = {0};
		dm_instr_info info;
		memset(&info, 0, sizeof info);
		// a reaped bin-store copy comes back from its R2 pack
		rc = mbid ? dm_binary_load(db, mbid, &mb, err)
				  : dm_err_set(err, DM_EINVAL, "module %s is not in the corpus", sha);
		if (!rc) rc = dm_wasm_instrument_access(mb.p, mb.n, &ins, &info, err);
		// the instrumented module would pass a runtime limit (a body over 7,654,321 bytes); a retry
		// cannot help
		if (rc == DM_ELIMIT) rc = DM_EDISCARD;
		if (rc == DM_ENOTSUP && strcmp(err->msg, "not built yet")) rc = DM_EINVAL;
		if (!rc) {
			snprintf(pmod, sizeof pmod, "%s.instrumented.wasm", out);
			rc = dm_write_file(pmod, ins.p, ins.n, err);
			if (!rc) dm_spool_register(db, pmod, "adapt-out", 0, NULL);
		}
		dm_instr_info_free(&info);
		dm_buf_free(&mb);
		dm_buf_free(&ins);
		if (rc) return rc;
	}
	const char* dh = getenv("DOCKER_HOST");
	int rootless = dh && strstr(dh, "/run/user/") != NULL;
	char *argv[96], buf[16384];
	if (!dm_adapt_argv(
			dm_root(), adapter, size, out, pmod[0] ? pmod : NULL, name, rootless, argv, 96, buf,
			sizeof buf
		))
		return dm_err_set(err, DM_EINVAL, "sandbox argv too long");
	char logp[PATH_MAX];
	snprintf(logp, sizeof logp, "%s/run.log", out);
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 1, logp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	posix_spawn_file_actions_adddup2(&fa, 1, 2);
	pid_t pid;
	int sp = posix_spawnp(&pid, "docker", &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	if (sp) return dm_err_set(err, DM_ESUB, "cannot spawn docker: %s", strerror(sp));
	double t0 = mono_s();
	int status = 0, done = 0, killed = 0;
	while (!done) {
		pid_t w = waitpid(pid, &status, WNOHANG);
		if (w == pid)
			done = 1;
		else if (w < 0 && errno != EINTR)
			break;
		else if (!killed && mono_s() - t0 > timeout) {
			char* k[] = {"docker", "kill", name, NULL};
			pid_t kp;
			if (!posix_spawnp(&kp, "docker", NULL, NULL, k, environ)) waitpid(kp, NULL, 0);
			killed = 1;
		}
		else {
			struct timespec ts2 = {0, 200 * 1000 * 1000};
			nanosleep(&ts2, NULL);
		}
	}
	dm_adapt_result r;
	char kept[PATH_MAX] = "";
	if (killed || !WIFEXITED(status) || WEXITSTATUS(status)) {
		dm_error ke;
		if (dm_adapt_keep_log(logp, adapter, size, profile, kept, sizeof kept, &ke))
			snprintf(kept, sizeof kept, "%s (not kept: %s)", logp, ke.msg);
	}
	if (killed)
		rc = dm_err_set(
			err, DM_ESUB, "adapter %s/%s ran past %d s (see %s)", adapter, size, timeout, kept
		);
	else if (WIFEXITED(status) && WEXITSTATUS(status) == DM_ADAPT_EXIT_NOT_APPLICABLE)
		rc = dm_err_set(
			err, DM_EDISCARD, "adapter %s/%s: the workload does not apply (exit %d, see %s)",
			adapter, size, DM_ADAPT_EXIT_NOT_APPLICABLE, kept
		);
	else if (!WIFEXITED(status) || WEXITSTATUS(status))
		rc = dm_err_set(
			err, DM_ESUB, "adapter %s/%s exited %d (see %s)", adapter, size,
			WIFEXITED(status) ? WEXITSTATUS(status) : -1, kept
		);
	else
		rc = dm_adapt_ingest(db, out, run, j->ref, &r, err);
	if (rc) {
		// a failed run leaves nothing the registry needs; its files are scratch
		scratch_rest(db, out, -j->ref, NULL);
		dm_spool_register_dir(db, out, "adapt-out", -j->ref, NULL);
	}
	else
		dm_log(
			DM_LOG_INFO, "adapt %s/%s%s: %d snapshots, %u pages changed (max %u), q %d%s", adapter,
			size, profile ? " (profile)" : "", r.nsnaps, r.pages_changed, r.max_changed, r.q,
			r.sem == 1   ? ", verified"
			: r.sem == 2 ? ", self-reported"
						 : ""
		);
	if (pmod[0])
		dm_db_run(
			db,
			"UPDATE spool_files SET uploaded=1, r2_key='none:adapt-scratch', md5='none' WHERE "
			"path=?"
			" AND reaped=0",
			"s", pmod
		);
	return rc;
}

// #endregion
