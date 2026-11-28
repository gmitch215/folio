// Corpus parser and resolvers. Hermetic: API responses come from the cache seam (cache files named
// by sha256 of "variant\nurl"), and dm_test_offline makes an uncached request fail.
// DM_CORPUS_CHECK=<yaml> runs the list-only check over that corpus and prints per-source counts.
#include "../../src/core/io.h"
#include "../../src/core/util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern int dm_test_offline;

static int checks, fails;
#define CHECK(c)                                                                                   \
	do {                                                                                           \
		checks++;                                                                                  \
		if (!(c)) {                                                                                \
			fails++;                                                                               \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                           \
		}                                                                                          \
	} while (0)

typedef struct col {
	dm_item* v;
	size_t n, cap;
} col;

static int collect(void* u, const dm_item* it) {
	col* c = u;
	if (c->n == c->cap) {
		c->cap = c->cap ? c->cap * 2 : 64;
		c->v = realloc(c->v, c->cap * sizeof *c->v);
		if (!c->v) abort();
	}
	c->v[c->n++] = *it;
	return 0;
}

static void write_text(const char* path, const char* text) {
	FILE* f = fopen(path, "wb");
	if (!f) abort();
	fputs(text, f);
	fclose(f);
}

// same key as src/resolve.c cache_name: sha256 of "variant\nurl"
static void cache_put(
	const char* dir, const char* variant, const char* url, const char* body, long code
) {
	char key[4200], hex[65], path[1024];
	snprintf(key, sizeof key, "%s\n%s", variant, url);
	dm_sha256_hex(key, strlen(key), hex);
	snprintf(path, sizeof path, "%s/%s.body", dir, hex);
	write_text(path, body);
	snprintf(path, sizeof path, "%s/%s.code", dir, hex);
	char cs[32];
	snprintf(cs, sizeof cs, "%ld\n", code);
	write_text(path, cs);
}

static void cache_put_file(
	const char* dir, const char* variant, const char* url, const char* file
) {
	dm_buf b = {0};
	dm_error e;
	if (dm_read_file(file, &b, 0, &e)) abort();
	dm_buf_put(&b, "", 1), b.n--;
	cache_put(dir, variant, url, (const char*) b.p, 200);
	dm_buf_free(&b);
}

static char base[256];

static dm_corpus* parse_text(const char* text, dm_error* e) {
	char path[300];
	snprintf(path, sizeof path, "%s/c.yaml", base);
	write_text(path, text);
	dm_corpus* c = NULL;
	dm_corpus_parse(path, &c, e);
	return c;
}

static int expect_reject(const char* text, const char* needle) {
	dm_error e = {0};
	dm_corpus* c = parse_text(text, &e);
	int ok = c == NULL && e.code == DM_EINVAL && strstr(e.msg, needle) != NULL;
	if (!ok) fprintf(stderr, "  reject msg: %s (code %d)\n", e.msg, e.code);
	dm_corpus_free(c);
	return ok;
}

static void test_parser(void) {
	dm_error e = {0};
	dm_corpus* c = NULL;
	int rc = dm_corpus_parse("corpus/derived-v1.yaml", &c, &e);
	CHECK(rc == DM_OK && c && c->nsources > 0 && !strcmp(c->id, "derived-v1") && c->version == 1);
	CHECK(c && strlen(c->sha256) == 64);
	dm_corpus_free(c);

	CHECK(expect_reject(
		"corpus: t\nversion: 1\nsources:\n  - id: a\n    kind: archive\n"
		"    domain: mixed\n    url: https://x.example/a\n    bogus: 1\n",
		":8:"
	));
	CHECK(expect_reject(
		"corpus: t\nversion: 1\nsources:\n  - id: a\n    kind: nope\n"
		"    domain: mixed\n",
		"unknown kind"
	));
	CHECK(expect_reject(
		"corpus: t\nversion: 1\nsources:\n  - id: a\n    kind: archive\n"
		"    domain: games-and-stuff\n    url: https://x.example/a\n",
		"domain"
	));
	CHECK(expect_reject(
		"corpus: t\nversion: 1\nsources:\n  - id: a\n    kind: archive\n"
		"    domain: mixed\n    url: https://x.example/a\n  - id: a\n    kind: archive\n"
		"    domain: mixed\n    url: https://x.example/b\n",
		"duplicate source id"
	));
	CHECK(expect_reject(
		"corpus: t\nversion: 1\nsources:\n  - id: a\n    kind: npm\n"
		"    domain: mixed\n    package: p\n    versions: last:0\n    mode: wasm-files\n",
		"versions"
	));
	CHECK(expect_reject(
		"corpus: t\nversion: 1\nsources:\n  - id: a\n    kind: archive\n"
		"    domain: mixed\n",
		"needs 'url'"
	));
	CHECK(expect_reject("corpus: t\nversion: 2\nsources: []\n", "version"));
}

static void test_list_and_archive(const char* dir) {
	char lp[300];
	snprintf(lp, sizeof lp, "%s/list.txt", dir);
	write_text(lp, "# a comment\nhttps://h.example/a.wasm\t1234\n\nhttps://h.example/b.tar.gz\n");
	dm_error e = {0};
	dm_corpus* c = parse_text(
		"corpus: t\nversion: 1\nsources:\n"
		"  - id: lst\n    kind: url-list\n    domain: mixed\n    file: list.txt\n"
		"  - id: arc\n    kind: archive\n    domain: mixed\n    url: https://h.example/x.zip\n",
		&e
	);
	CHECK(c != NULL);
	if (!c) return;
	col cl = {0};
	char cache[300];
	snprintf(cache, sizeof cache, "%s/cache", base);
	mkdir(cache, 0700);
	CHECK(dm_resolve_source(&c->sources[0], cache, collect, &cl, &e) == DM_OK);
	CHECK(cl.n == 2);
	CHECK(cl.n == 2 && cl.v[0].expect_size == 1234 && cl.v[1].expect_size == -1);
	CHECK(cl.n == 2 && !strcmp(cl.v[0].hint, "wasm") && !strcmp(cl.v[1].hint, "archive"));
	col ca = {0};
	CHECK(
		dm_resolve_source(&c->sources[1], cache, collect, &ca, &e) == DM_OK && ca.n == 1 &&
		!strcmp(ca.v[0].url, "https://h.example/x.zip")
	);
	free(cl.v), free(ca.v);
	dm_corpus_free(c);
}

static void test_template(const char* dir) {
	dm_error e = {0};
	dm_corpus* c = parse_text(
		"corpus: t\nversion: 1\nsources:\n"
		"  - id: tpl\n    kind: url-template\n    domain: mixed\n"
		"    template: https://h.example/{ver}/{os}.wasm\n"
		"    vars:\n      ver: [1, 2]\n      os: [a, b, c]\n",
		&e
	);
	CHECK(c != NULL);
	if (!c) return;
	char cache[300];
	snprintf(cache, sizeof cache, "%s/cache", dir);
	col cl = {0};
	CHECK(dm_resolve_source(&c->sources[0], cache, collect, &cl, &e) == DM_OK);
	CHECK(cl.n == 6);
	CHECK(cl.n == 6 && !strcmp(cl.v[0].url, "https://h.example/1/a.wasm"));
	CHECK(cl.n == 6 && !strcmp(cl.v[5].url, "https://h.example/2/c.wasm"));
	free(cl.v);
	dm_corpus_free(c);
}

static void test_local(const char* dir) {
	char keep[300], other[300];
	snprintf(keep, sizeof keep, "%s/keep/import/z", dir);
	snprintf(other, sizeof other, "%s/other", dir);
	mkdir(dir, 0700);
	char k1[320], k2[320];
	snprintf(k1, sizeof k1, "%s/keep", dir), mkdir(k1, 0700);
	snprintf(k1, sizeof k1, "%s/keep/import", dir), mkdir(k1, 0700);
	mkdir(keep, 0700);
	mkdir(other, 0700);
	snprintf(k1, sizeof k1, "%s/a.wasm", keep), snprintf(k2, sizeof k2, "%s/b.bin", keep);
	write_text(k1, "x"), write_text(k2, "yy");
	char secret[320], leak[320], dotdot[400];
	snprintf(secret, sizeof secret, "%s/secret.wasm", other), write_text(secret, "s");
	snprintf(leak, sizeof leak, "%s/leak.wasm", keep);
	snprintf(k1, sizeof k1, "%s/keep/import/escape", dir);
	if (symlink(secret, leak) || symlink(other, k1)) abort();
	snprintf(dotdot, sizeof dotdot, "%s/keep/import/../../other", dir);
	setenv("DERIVED_ROOT", dir, 1);
	dm_error e = {0};
	char text[2048];
	snprintf(
		text, sizeof text,
		"corpus: t\nversion: 1\nsources:\n"
		"  - id: loc\n    kind: local\n    domain: mixed\n    path: %s\n"
		"  - id: out\n    kind: local\n    domain: mixed\n    path: %s\n"
		"  - id: esc\n    kind: local\n    domain: mixed\n    path: %s\n"
		"  - id: dots\n    kind: local\n    domain: mixed\n    path: %s\n",
		keep, other, k1, dotdot
	);
	dm_corpus* c = parse_text(text, &e);
	CHECK(c != NULL);
	if (!c) return;
	col cl = {0};
	// the symlink to secret.wasm inside keep/import is not listed
	CHECK(dm_resolve_source(&c->sources[0], dir, collect, &cl, &e) == DM_OK && cl.n == 2);
	CHECK(dm_resolve_source(&c->sources[1], dir, collect, &cl, &e) == DM_EREFUSE);
	CHECK(dm_resolve_source(&c->sources[2], dir, collect, &cl, &e) == DM_EREFUSE);
	CHECK(dm_resolve_source(&c->sources[3], dir, collect, &cl, &e) == DM_EREFUSE);
	CHECK(cl.n == 2);
	unsetenv("DERIVED_ROOT");
	CHECK(dm_resolve_source(&c->sources[0], dir, collect, &cl, &e) == DM_EREFUSE);
	setenv("DERIVED_ROOT", dir, 1);
	free(cl.v);
	dm_corpus_free(c);
}

static void test_npm(const char* cache) {
	cache_put(
		cache, "abbrev", "https://registry.npmjs.org/pkg",
		"{\"dist-tags\":{\"latest\":\"1.1.0\"},\"versions\":{"
		"\"1.0.0\":{\"dist\":{\"tarball\":\"https://registry.npmjs.org/pkg/-/pkg-1.0.0.tgz\"}},"
		"\"1.1.0\":{\"dist\":{\"tarball\":\"https://registry.npmjs.org/pkg/-/pkg-1.1.0.tgz\"}}}}",
		200
	);
	cache_put(
		cache, "", "https://data.jsdelivr.com/v1/packages/npm/pkg@1.0.0?structure=flat",
		"{\"files\":[{\"name\":\"/a.wasm\",\"size\":5},{\"name\":\"/README.md\",\"size\":3},"
		"{\"name\":\"/big.js\",\"size\":40000}]}",
		200
	);
	cache_put(
		cache, "", "https://data.jsdelivr.com/v1/packages/npm/pkg@1.1.0?structure=flat",
		"{\"files\":[{\"name\":\"/b.wasm\",\"size\":7}]}", 200
	);
	cache_put(cache, "", "https://data.jsdelivr.com/v1/packages/npm/pkg@1.0.0", "{}", 200);
	cache_put(
		cache, "full", "https://registry.npmjs.org/pkg",
		"{\"dist-tags\":{\"latest\":\"1.1.0\"},\"time\":{\"created\":\"2026-01-01\","
		"\"1.0.0\":\"2026-01-02T00:00:00.000Z\",\"1.1.0\":\"2026-02-02T00:00:00.000Z\"},"
		"\"versions\":{\"1.0.0\":{\"dist\":{\"tarball\":\"https://t/1.0.0.tgz\"}},"
		"\"1.1.0\":{\"dist\":{\"tarball\":\"https://t/1.1.0.tgz\"}}}}",
		200
	);

	dm_error e = {0};
	dm_corpus* c = parse_text(
		"corpus: t\nversion: 1\nsources:\n"
		"  - id: all\n    kind: npm\n    domain: mixed\n    package: pkg\n"
		"    versions: all\n    mode: wasm-files\n    scan_js: true\n"
		"  - id: tb\n    kind: npm\n    domain: mixed\n    package: pkg\n"
		"    versions: latest\n    mode: tarball\n"
		"  - id: last\n    kind: npm\n    domain: mixed\n    package: pkg\n"
		"    versions: last:1\n    mode: tarball\n"
		"  - id: lim\n    kind: npm\n    domain: mixed\n    package: pkg\n"
		"    versions: all\n    mode: tarball\n    limit: 1\n",
		&e
	);
	CHECK(c != NULL);
	if (!c) return;
	col cl = {0};
	CHECK(dm_resolve_source(&c->sources[0], cache, collect, &cl, &e) == DM_OK);
	CHECK(cl.n == 3);
	// newest version first: the dist-tag latest 1.1.0, then 1.0.0
	CHECK(cl.n == 3 && !strcmp(cl.v[0].url, "https://cdn.jsdelivr.net/npm/pkg@1.1.0/b.wasm"));
	CHECK(cl.n == 3 && cl.v[1].expect_size == 5 && !strcmp(cl.v[1].lineage_key, "pkg"));
	CHECK(cl.n == 3 && !strcmp(cl.v[2].hint, "js") && cl.v[2].expect_size == 40000);
	free(cl.v), cl.v = NULL, cl.n = cl.cap = 0;
	CHECK(
		dm_resolve_source(&c->sources[1], cache, collect, &cl, &e) == DM_OK && cl.n == 1 &&
		!strcmp(cl.v[0].url, "https://registry.npmjs.org/pkg/-/pkg-1.1.0.tgz")
	);
	free(cl.v), cl.v = NULL, cl.n = cl.cap = 0;
	CHECK(
		dm_resolve_source(&c->sources[2], cache, collect, &cl, &e) == DM_OK && cl.n == 1 &&
		!strcmp(cl.v[0].url, "https://t/1.1.0.tgz")
	);
	free(cl.v), cl.v = NULL, cl.n = cl.cap = 0;
	CHECK(
		dm_resolve_source(&c->sources[3], cache, collect, &cl, &e) == DM_OK && cl.n == 1 &&
		!strcmp(cl.v[0].url, "https://registry.npmjs.org/pkg/-/pkg-1.1.0.tgz")
	);
	free(cl.v);
	dm_corpus_free(c);
}

static void test_search(const char* cache) {
	const char* w[3] = {
		"quality=1&popularity=0&maintenance=0", "quality=0&popularity=1&maintenance=0",
		"quality=0&popularity=0&maintenance=1"
	};
	const char* objs[3] = {
		"{\"objects\":[{\"package\":{\"name\":\"zeta\"}},{\"package\":{\"name\":\"alpha\"}}]}",
		"{\"objects\":[{\"package\":{\"name\":\"alpha\"}},{\"package\":{\"name\":\"mid\"}}]}",
		"{\"objects\":[{\"package\":{\"name\":\"mid\"}},{\"package\":{\"name\":\"zeta\"}}]}"
	};
	for (int i = 0; i < 3; i++) {
		char url[512];
		snprintf(
			url, sizeof url,
			"https://registry.npmjs.org/-/v1/search?text=wasm&size=250"
			"&from=0&%s",
			w[i]
		);
		cache_put(cache, "", url, objs[i], 200);
	}
	// each name's registry document and its jsDelivr listing; mid lists no module
	cache_put(
		cache, "abbrev", "https://registry.npmjs.org/alpha",
		"{\"dist-tags\":{\"latest\":\"1.0.0\"},\"versions\":{\"1.0.0\":{}}}", 200
	);
	cache_put(
		cache, "abbrev", "https://registry.npmjs.org/mid",
		"{\"dist-tags\":{\"latest\":\"1.0.0\"},\"versions\":{\"1.0.0\":{}}}", 200
	);
	cache_put(
		cache, "abbrev", "https://registry.npmjs.org/zeta",
		"{\"dist-tags\":{\"latest\":\"1.0.0\"},\"versions\":{\"1.0.0\":{}}}", 200
	);
	cache_put(
		cache, "", "https://data.jsdelivr.com/v1/packages/npm/alpha@1.0.0?structure=flat",
		"{\"files\":[{\"name\":\"/a.wasm\",\"size\":5}]}", 200
	);
	cache_put(
		cache, "", "https://data.jsdelivr.com/v1/packages/npm/mid@1.0.0?structure=flat",
		"{\"files\":[{\"name\":\"/index.js\",\"size\":5}]}", 200
	);
	cache_put(
		cache, "", "https://data.jsdelivr.com/v1/packages/npm/zeta@1.0.0?structure=flat",
		"{\"files\":[{\"name\":\"/z.wasm\",\"size\":9}]}", 200
	);
	// a package whose three newest versions ship no module: the probe stops, one listing saved
	cache_put(
		cache, "abbrev", "https://registry.npmjs.org/quiet",
		"{\"dist-tags\":{\"latest\":\"1.0.3\"},\"versions\":{\"1.0.0\":{},\"1.0.1\":{},"
		"\"1.0.2\":{},\"1.0.3\":{}}}",
		200
	);
	for (int v = 1; v <= 3; v++) {
		char url[300];
		snprintf(
			url, sizeof url,
			"https://data.jsdelivr.com/v1/packages/npm/quiet@1.0.%d"
			"?structure=flat",
			v
		);
		cache_put(cache, "", url, "{\"files\":[{\"name\":\"/index.js\",\"size\":10}]}", 200);
	}
	for (int i = 0; i < 3; i++) {
		char url[512];
		snprintf(
			url, sizeof url,
			"https://registry.npmjs.org/-/v1/search?text=quiet&size=250"
			"&from=0&%s",
			w[i]
		);
		cache_put(cache, "", url, "{\"objects\":[{\"package\":{\"name\":\"quiet\"}}]}", 200);
	}
	dm_error e = {0};
	dm_corpus* c = parse_text(
		"corpus: t\nversion: 1\nsources:\n"
		"  - id: srch\n    kind: npm-search\n    domain: mixed\n    queries: [wasm]\n"
		"    max: 250\n"
		"  - id: all\n    kind: npm-search\n    domain: mixed\n    queries: [quiet]\n"
		"    max: 250\n    versions: all\n",
		&e
	);
	CHECK(c != NULL);
	if (!c) return;
	col cl = {0};
	CHECK(dm_resolve_source(&c->sources[0], cache, collect, &cl, &e) == DM_OK);
	CHECK(cl.n == 2);
	CHECK(cl.n == 2 && !strcmp(cl.v[0].url, "https://cdn.jsdelivr.net/npm/alpha@1.0.0/a.wasm"));
	CHECK(cl.n == 2 && !strcmp(cl.v[1].url, "https://cdn.jsdelivr.net/npm/zeta@1.0.0/z.wasm"));
	char stats[320], line[128] = "";
	snprintf(stats, sizeof stats, "%s/srch.stats", cache);
	FILE* sf = fopen(stats, "rb");
	if (sf) {
		for (int i = 0; i < 3 && fgets(line, sizeof line, sf); i++)
			if (!strncmp(line, "names\t", 6)) break;
		fclose(sf);
	}
	CHECK(sf != NULL && !strcmp(line, "names\t3\n"));
	free(cl.v), cl.v = NULL, cl.n = cl.cap = 0;
	// 1.0.3, 1.0.2 and 1.0.1 list no module, so 1.0.0 is never listed
	CHECK(dm_resolve_source(&c->sources[1], cache, collect, &cl, &e) == DM_OK && cl.n == 0);
	snprintf(stats, sizeof stats, "%s/all.stats", cache);
	sf = fopen(stats, "rb");
	int probed = 0;
	if (sf) {
		while (fgets(line, sizeof line, sf))
			if (!strcmp(line, "probed_out\t1\n")) probed = 1;
		fclose(sf);
	}
	CHECK(probed);
	free(cl.v);
	dm_corpus_free(c);
}

static void test_pyodide_and_conda(const char* dir) {
	char real[400];
	snprintf(real, sizeof real, "%s/cache", dir);
	cache_put_file(
		real, "", "https://data.jsdelivr.com/v1/packages/npm/pyodide",
		"tests/fixtures/io/api/jsdelivr-pyodide-versions.json"
	);
	cache_put_file(
		real, "", "https://cdn.jsdelivr.net/pyodide/v0.27.7/full/pyodide-lock.json",
		"tests/fixtures/io/api/pyodide-lock-0.27.7.json"
	);
	// the versions list holds this version; both lock and repodata are missing, so it is skipped
	dm_error e = {0};
	char lst[1024];
	snprintf(lst, sizeof lst, "{\"versions\":[{\"version\":\"0.27.7\"},{\"version\":\"0.0.1\"}]}");
	cache_put(real, "", "https://data.jsdelivr.com/v1/packages/npm/pyodide", lst, 200);
	cache_put(real, "", "https://cdn.jsdelivr.net/pyodide/v0.0.1/full/pyodide-lock.json", "", 404);
	cache_put(real, "", "https://cdn.jsdelivr.net/pyodide/v0.0.1/full/repodata.json", "", 404);
	cache_put(
		real, "", "https://repo.example/chan/sub/repodata.json",
		"{\"packages\":{\"a-1.tar.bz2\":{\"size\":10,\"name\":\"a\"}},"
		"\"packages.conda\":{\"b-2.conda\":{\"size\":20,\"name\":\"b\"}}}",
		200
	);
	dm_corpus* c = parse_text(
		"corpus: t\nversion: 1\nsources:\n"
		"  - id: pyo\n    kind: pyodide\n    domain: mixed\n"
		"  - id: cnd\n    kind: conda\n    domain: mixed\n"
		"    channel: https://repo.example/chan\n    subdir: sub\n",
		&e
	);
	CHECK(c != NULL);
	if (!c) return;
	col cl = {0};
	CHECK(dm_resolve_source(&c->sources[0], real, collect, &cl, &e) == DM_OK);
	size_t lock_items = cl.n;
	CHECK(lock_items > 50);
	int saw_wasm = 0;
	for (size_t i = 0; i < cl.n; i++)
		if (!strcmp(cl.v[i].url, "https://cdn.jsdelivr.net/pyodide/v0.27.7/full/pyodide.asm.wasm"))
			saw_wasm = 1;
	CHECK(saw_wasm);
	char skips[420];
	snprintf(skips, sizeof skips, "%s/pyo.skips", real);
	FILE* f = fopen(skips, "rb");
	char line[256] = "";
	if (f) {
		if (!fgets(line, sizeof line, f)) line[0] = 0;
		fclose(f);
	}
	CHECK(f != NULL && strstr(line, "0.0.1") != NULL);
	free(cl.v), cl.v = NULL, cl.n = cl.cap = 0;
	CHECK(dm_resolve_source(&c->sources[1], real, collect, &cl, &e) == DM_OK && cl.n == 2);
	CHECK(cl.n == 2 && cl.v[0].expect_size == 10 && !strcmp(cl.v[1].lineage_key, "b"));
	free(cl.v);
	dm_corpus_free(c);
}

static void test_caps(const char* dir) {
	char lp[300];
	snprintf(lp, sizeof lp, "%s/caps.txt", dir);
	write_text(
		lp, "https://h.example/download/v2/a.zip\t10\n"
			"https://h.example/download/v2/b.zip\t20\n"
			"https://h.example/download/v1/c.zip\t30\n"
			"https://h.example/download/v1/big.zip\t900\n"
	);
	CHECK(expect_reject(
		"corpus: t\nversion: 1\nsources:\n  - id: a\n    kind: url-list\n"
		"    domain: mixed\n    file: caps.txt\n    limit: 0\n",
		"'limit' is 1..100000"
	));
	CHECK(expect_reject(
		"corpus: t\nversion: 1\nsources:\n  - id: a\n    kind: npm\n"
		"    domain: mixed\n    package: p\n    versions: all\n    mode: tarball\n"
		"    max_bytes: nope\n",
		"'max_bytes' is a byte count"
	));
	dm_error e = {0};
	dm_corpus* c = parse_text(
		"corpus: t\nversion: 1\nsources:\n"
		"  - id: capn\n    kind: url-list\n    domain: mixed\n    file: caps.txt\n    limit: 1\n"
		"  - id: caps\n    kind: url-list\n    domain: mixed\n    file: caps.txt\n"
		"    max_bytes: 100\n",
		&e
	);
	CHECK(c != NULL);
	if (!c) return;
	// limit 1 keeps the first release (v2), both of its files
	col cl = {0};
	CHECK(
		dm_resolve_source(&c->sources[0], dir, collect, &cl, &e) == DM_OK && cl.n == 2 &&
		!strstr(cl.v[1].url, "c.zip")
	);
	free(cl.v), cl.v = NULL, cl.n = cl.cap = 0;
	// the 900-byte item is over the cap; its drop is recorded in the skips file
	CHECK(dm_resolve_source(&c->sources[1], dir, collect, &cl, &e) == DM_OK && cl.n == 3);
	free(cl.v);
	char skips[320], line[160] = "";
	snprintf(skips, sizeof skips, "%s/caps.skips", dir);
	FILE* f = fopen(skips, "rb");
	if (f) {
		if (!fgets(line, sizeof line, f)) line[0] = 0;
		fclose(f);
	}
	CHECK(f != NULL && strstr(line, "1 over max_bytes") != NULL);
	dm_corpus_free(c);
}

// fuzz regression (tests/fuzz/crashes/resolve_json): a last:N registry document with no `time`
// object gave qsort a NULL base with zero elements; the body is the crash input without byte 0
static void test_npm_no_time(const char* dir) {
	char real[400];
	snprintf(real, sizeof real, "%s/cache", dir);
	cache_put(
		real, "full", "https://registry.npmjs.org/fzpkg", "{\"versions\":[],\"dist-tags\":null}",
		200
	);
	dm_error e = {0};
	dm_corpus* c = parse_text(
		"corpus: t\nversion: 1\nsources:\n"
		"  - id: fz\n    kind: npm\n    package: fzpkg\n    versions: last:12\n"
		"    mode: wasm-files\n    domain: mixed\n",
		&e
	);
	CHECK(c != NULL);
	if (!c) return;
	col cl = {0};
	CHECK(dm_resolve_source(&c->sources[0], real, collect, &cl, &e) == DM_OK && cl.n == 0);
	free(cl.v);
	dm_corpus_free(c);
}

// the pages are real responses (tests/fixtures/io/api), seeded under the resolver's cache keys
static void test_wasmer(const char* dir) {
	char real[400], skips[420], stats[420];
	snprintf(real, sizeof real, "%s/cache", dir);
	// one page: the request size is the remaining limit (7), so the key is first=7
	cache_put_file(
		real, "gql", "packages first=7 offset=0 versions=latest",
		"tests/fixtures/io/api/wasmer-latest-first7.json"
	);
	cache_put_file(
		real, "gql", "packages first=20 offset=0 versions=all",
		"tests/fixtures/io/api/wasmer-all-first20.json"
	);
	// a cache miss must fail here, not reach the registry
	dm_test_offline = 1;
	dm_error e = {0};
	dm_corpus* c = parse_text(
		"corpus: t\nversion: 1\nsources:\n"
		"  - id: wl\n    kind: wasmer\n    versions: latest\n    limit: 7\n    domain: mixed\n"
		"  - id: wa\n    kind: wasmer\n    versions: all\n    limit: 20\n    domain: mixed\n",
		&e
	);
	CHECK(c != NULL);
	if (!c) {
		dm_test_offline = 0;
		return;
	}

	// seven packages on one page: two have a .webc, five are skipped as no-webc
	col cl = {0};
	CHECK(dm_resolve_source(&c->sources[0], real, collect, &cl, &e) == DM_OK && cl.n == 2);
	CHECK(
		cl.n == 2 &&
		!strcmp(
			cl.v[0].url, "https://cdn.wasmer.io/webcimages/"
						 "5f1c4cfff9b20c9521055bc46a3faa0b2a131448d467ff36804cd706b32724c0.webc"
		) &&
		cl.v[0].expect_size == 1223 && !strcmp(cl.v[0].hint, "webc") &&
		!strcmp(cl.v[0].lineage_key, "wasmer-integration-tests/node-lookup-d417110b98dc4ae5")
	);
	CHECK(
		cl.n == 2 &&
		!strcmp(
			cl.v[1].url, "https://cdn.wasmer.io/webcimages/"
						 "5bb42581c009d5bc8d3dd2d22ea12676cfc28bd2e09853c734a022dd581e6158.webc"
		) &&
		cl.v[1].expect_size == 1430
	);
	snprintf(stats, sizeof stats, "%s/wl.stats", real);
	FILE* f = fopen(stats, "rb");
	char line[64] = "";
	if (f) {
		if (!fgets(line, sizeof line, f)) line[0] = 0;
		fclose(f);
	}
	CHECK(!strcmp(line, "packages 7\n"));
	snprintf(skips, sizeof skips, "%s/wl.skips", real);
	f = fopen(skips, "rb");
	int nskip = 0;
	if (f) {
		while (fgets(line, sizeof line, f)) nskip += strstr(line, "no-webc") != NULL;
		fclose(f);
	}
	CHECK(nskip == 5);

	// versions all: 20 packages, 14 usable versions (yanked and webc-less versions are skipped)
	free(cl.v), cl.v = NULL, cl.n = cl.cap = 0;
	CHECK(dm_resolve_source(&c->sources[1], real, collect, &cl, &e) == DM_OK && cl.n == 14);
	free(cl.v);
	dm_corpus_free(c);
	dm_test_offline = 0;
}

// packages whose manifest declares a WASI command entrypoint go out before the rest, each group in
// listing order
#define MANI(name, runner)                                                                         \
	"\"{\\\"entrypoint\\\":\\\"" name "\\\",\\\"commands\\\":{\\\"" name                           \
	"\\\":{\\\"runner\\\":\\\"" runner "\\\"}}}\""
#define NODE(name, mani, size)                                                                     \
	"{\"node\":{\"packageName\":\"" name                                                           \
	"\",\"namespace\":\"n\",\"lastVersion\":{\"version\":\"1\","                                   \
	"\"piritaManifest\":" mani ",\"webcV3\":{\"webcUrl\":\"https://x/" name                        \
	".webc\",\"fileSize\":" size "}}}}"

static void test_wasmer_order(const char* dir) {
	char real[400];
	snprintf(real, sizeof real, "%s/cache", dir);
	cache_put(
		real, "gql", "packages first=6 offset=0 versions=latest",
		"{\"data\":{\"packages\":{\"pageInfo\":{\"hasNextPage\":false,\"endCursor\":null},"
		"\"edges\":[" NODE("a", "null", "1") "," NODE(
			"b", MANI("b", "https://webc.org/runner/wasi"), "2"
		) "," NODE("c", MANI("c", "https://webc.org/runner/wcgi"), "3") ","
		// declares a wasi command but no entrypoint: not a command entrypoint
		NODE(
			"d",
			"\"{\\\"commands\\\":{\\\"d\\\":{\\\"runner\\\":\\\"https://webc.org/runner/"
			"wasi\\\"}}}\"",
			"4"
		) "," NODE("e", MANI("e", "https://webc.org/runner/wasi/command@unstable_"), "5") ","
		// an unparsable manifest string is not a command either
		NODE("f", "\"not json\"", "6") "]}}}",
		200
	);
	dm_test_offline = 1;
	dm_error e = {0};
	dm_corpus* c = parse_text(
		"corpus: t\nversion: 1\nsources:\n"
		"  - id: wo\n    kind: wasmer\n    versions: latest\n    limit: 6\n    domain: mixed\n",
		&e
	);
	CHECK(c != NULL);
	if (!c) {
		dm_test_offline = 0;
		return;
	}
	col cl = {0};
	CHECK(dm_resolve_source(&c->sources[0], real, collect, &cl, &e) == DM_OK && cl.n == 6);
	const char* want[] = {"https://x/b.webc", "https://x/e.webc", "https://x/a.webc",
						  "https://x/c.webc", "https://x/d.webc", "https://x/f.webc"};
	for (size_t i = 0; i < 6 && i < cl.n; i++) CHECK(!strcmp(cl.v[i].url, want[i]));
	CHECK(cl.n == 6 && cl.v[0].expect_size == 2 && !strcmp(cl.v[0].lineage_key, "n/b"));
	char stats[420], line[64] = "";
	snprintf(stats, sizeof stats, "%s/wo.stats", real);
	FILE* f = fopen(stats, "rb");
	int ok = 0;
	while (f && fgets(line, sizeof line, f)) ok += !strcmp(line, "wasi_entrypoint 2\n");
	if (f) fclose(f);
	CHECK(ok == 1);
	free(cl.v);
	dm_corpus_free(c);

	// skip_namespaces drops a namespace before any of its packages is queued
	c = parse_text(
		"corpus: t\nversion: 1\nsources:\n"
		"  - id: ws\n    kind: wasmer\n    versions: latest\n    limit: 6\n    domain: mixed\n"
		"    skip_namespaces:\n      - other\n      - n\n",
		&e
	);
	CHECK(c != NULL);
	if (c) {
		cl = (col){0};
		CHECK(dm_resolve_source(&c->sources[0], real, collect, &cl, &e) == DM_OK && cl.n == 0);
		free(cl.v);
		dm_corpus_free(c);
	}
	dm_test_offline = 0;
}

// offset paging: a full page asks for the next offset, and an empty page ends the listing even when
// the registry says hasNextPage
static void test_wasmer_offset(const char* dir) {
	char real[400];
	snprintf(real, sizeof real, "%s/cache", dir);
	cache_put(
		real, "gql", "packages first=50 offset=0 versions=latest",
		"{\"data\":{\"packages\":{\"edges\":[" NODE("p1", "null", "1") "," NODE("p2", "null", "1") "," NODE("p3", "null", "1") "," NODE("p4", "null", "1") "," NODE(
			"p5", "null", "1"
		) "," NODE("p6", "null", "1") "," NODE("p7", "null", "1") "," NODE("p8", "null", "1") "," NODE("p9", "null", "1") "," NODE("p10", "null", "1") "]}}}",
		200
	);
	cache_put(
		real, "gql", "packages first=50 offset=10 versions=latest",
		"{\"data\":{\"packages\":{\"edges\":[" NODE("q1", "null", "1") "]}}}", 200
	);
	cache_put(
		real, "gql", "packages first=50 offset=11 versions=latest",
		"{\"data\":{\"packages\":{\"pageInfo\":{\"hasNextPage\":true},\"edges\":[]}}}", 200
	);
	dm_test_offline = 1;
	dm_error e = {0};
	dm_corpus* c = parse_text(
		"corpus: t\nversion: 1\nsources:\n"
		"  - id: wf\n    kind: wasmer\n    versions: latest\n    domain: mixed\n",
		&e
	);
	CHECK(c != NULL);
	if (c) {
		col cl = {0};
		CHECK(dm_resolve_source(&c->sources[0], real, collect, &cl, &e) == DM_OK && cl.n == 11);
		free(cl.v);
		dm_corpus_free(c);
	}
	dm_test_offline = 0;
}

static void test_offline(const char* cache) {
	dm_error e = {0};
	dm_corpus* c = parse_text(
		"corpus: t\nversion: 1\nsources:\n"
		"  - id: off\n    kind: npm\n    domain: mixed\n    package: nothere\n"
		"    versions: all\n    mode: wasm-files\n",
		&e
	);
	CHECK(c != NULL);
	if (!c) return;
	col cl = {0};
	dm_test_offline = 1;
	CHECK(dm_resolve_source(&c->sources[0], cache, collect, &cl, &e) == DM_ENOTSUP);
	dm_test_offline = 0;
	free(cl.v);
	dm_corpus_free(c);
}

// DM_CORPUS_CHECK=<yaml>: list-only counts per source, through the real network
static int corpus_check(const char* path) {
	dm_error e = {0};
	dm_corpus* c = NULL;
	if (dm_corpus_parse(path, &c, &e)) {
		fprintf(stderr, "corpus: %s\n", e.msg);
		return 1;
	}
	char cache[300];
	snprintf(cache, sizeof cache, "%s/cache", base);
	mkdir(cache, 0700);
	size_t total = 0;
	int tier1 = getenv("DM_CORPUS_TIER1") != NULL;
	// DM_CORPUS_ONLY=id1,id2 limits the check to the named sources
	const char* only = getenv("DM_CORPUS_ONLY");
	for (size_t i = 0; i < c->nsources; i++) {
		if (tier1 && c->sources[i].tier != 1) continue;
		if (only && !strstr(only, c->sources[i].id)) continue;
		col cl = {0};
		int rc = dm_resolve_source(&c->sources[i], cache, collect, &cl, &e);
		printf("%s\t%s\t%zu\trc=%d\n", c->sources[i].id, c->sources[i].kind, cl.n, rc);
		total += cl.n;
		free(cl.v);
	}
	printf("total\t%zu\n", total);
	dm_corpus_free(c);
	return 0;
}

// regression: a stop waited on an npm resolve doing thousands of uncached requests until systemd
// killed the daemon (first live run, 2026-11-25); a stop must end it before the next request
static void test_stop_flag(const char* dir) {
	char real[400];
	snprintf(real, sizeof real, "%s/stopcache", dir);
	mkdir(real, 0700);
	dm_error e = {0};
	dm_corpus* c = parse_text(
		"corpus: t\nversion: 1\nsources:\n"
		"  - id: st\n    kind: npm\n    package: some-uncached-package\n    versions: all\n"
		"    mode: wasm-files\n    domain: mixed\n",
		&e
	);
	CHECK(c != NULL);
	if (!c) return;
	col cl = {0};
	dm_stop_flag = 1;
	dm_test_offline = 1; // a missed check fails with "offline" instead of reaching the registry
	memset(&e, 0, sizeof e);
	CHECK(dm_resolve_source(&c->sources[0], real, collect, &cl, &e) != DM_OK);
	CHECK(strstr(e.msg, "stopping") != NULL);
	CHECK(cl.n == 0);
	dm_stop_flag = 0;
	dm_test_offline = 0;
	free(cl.v);
	dm_corpus_free(c);
}

int main(void) {
	snprintf(base, sizeof base, "/tmp/io-resolve-XXXXXX");
	if (!mkdtemp(base)) return 1;
	char cache[300];
	snprintf(cache, sizeof cache, "%s/cache", base);
	mkdir(cache, 0700);
	const char* check = getenv("DM_CORPUS_CHECK");
	if (check) return corpus_check(check);

	test_parser();
	test_list_and_archive(base);
	test_template(base);
	test_local(base);
	test_caps(base);
	test_npm(cache);
	test_search(cache);
	test_pyodide_and_conda(base);
	test_wasmer(base);
	test_wasmer_order(base);
	test_wasmer_offset(base);
	test_npm_no_time(base);
	test_stop_flag(base);
	test_offline(cache);
	printf("test_resolve: %d checks, %d failed\n", checks, fails);
	return fails ? 1 : 0;
}
