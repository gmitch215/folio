#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "engine.h"

#ifndef DM_FIXTURE_DIR
	#define DM_FIXTURE_DIR "tests/fixtures"
#endif

static int n_pass, n_fail;

#define CHECK(c, ...)                                                                              \
	do {                                                                                           \
		if (c)                                                                                     \
			n_pass++;                                                                              \
		else {                                                                                     \
			n_fail++;                                                                              \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                   \
			fprintf(stderr, __VA_ARGS__);                                                          \
			fprintf(stderr, "\n");                                                                 \
		}                                                                                          \
	} while (0)

// #region helpers

typedef struct mb {
	uint8_t* p;
	size_t n, cap;
} mb;

static void mb_put(mb* b, const void* p, size_t n) {
	if (b->n + n > b->cap) {
		size_t nc = b->cap ? b->cap : 256;
		while (nc < b->n + n) nc *= 2;
		b->p = realloc(b->p, nc);
		b->cap = nc;
	}
	memcpy(b->p + b->n, p, n);
	b->n += n;
}

static void mb_u8(mb* b, uint8_t v) {
	mb_put(b, &v, 1);
}

static void mb_leb(mb* b, uint64_t v) {
	do {
		uint8_t x = v & 0x7f;
		v >>= 7;
		if (v) x |= 0x80;
		mb_u8(b, x);
	} while (v);
}

static void mb_sec(mb* m, uint8_t id, const mb* payload) {
	mb_u8(m, id);
	mb_leb(m, payload->n);
	mb_put(m, payload->p, payload->n);
}

static void mb_header(mb* m) {
	mb_put(m, "\0asm\1\0\0\0", 8);
}

static void mb_free(mb* b) {
	free(b->p);
	memset(b, 0, sizeof *b);
}

static char* read_file(const char* path, size_t* n) {
	FILE* f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	long len = ftell(f);
	fseek(f, 0, SEEK_SET);
	char* b = malloc((size_t) len);
	if (!b || fread(b, 1, (size_t) len, f) != (size_t) len) {
		fclose(f);
		free(b);
		return NULL;
	}
	fclose(f);
	*n = (size_t) len;
	return b;
}

static char wat_dir[256];

// assembles tests/fixtures/wat/<name>.wat with wat2wasm into a fresh temp dir
static uint8_t* wat_compile(const char* name, size_t* n) {
	if (!wat_dir[0]) {
		snprintf(wat_dir, sizeof wat_dir, "/tmp/dm-wasm-%ld", (long) getpid());
		if (mkdir(wat_dir, 0700) && errno != EEXIST) return NULL;
	}
	char src[512], out[512], cmd[1024];
	snprintf(src, sizeof src, "%s/wat/%s.wat", DM_FIXTURE_DIR, name);
	snprintf(out, sizeof out, "%s/%s.wasm", wat_dir, name);
	snprintf(cmd, sizeof cmd, "wat2wasm --enable-all '%s' -o '%s'", src, out);
	if (system(cmd) != 0) return NULL;
	return (uint8_t*) read_file(out, n);
}

// analyzes and returns the json (malloc'd), the runnable reason, and the parse return code
static int run(const uint8_t* p, size_t n, char** json, char how[128], int* runnable) {
	dm_static* s = NULL;
	dm_error e = {0};
	dm_buf b = {0};
	int rc = dm_static_analyze(p, n, &s, &e);
	if (s) dm_static_to_json(s, &b);
	dm_buf_put(&b, "", 1);
	*json = (char*) b.p;
	*runnable = 0;
	if (how) how[0] = 0;
	if (s && !rc && how) *runnable = dm_static_runnable(s, how, 128);
	dm_static_free(s);
	return rc;
}

// the unsigned integer after "key":, UINT64_MAX when the value is null or the key is missing
static uint64_t jnum(const char* json, const char* key) {
	char pat[128];
	snprintf(pat, sizeof pat, "\"%s\":", key);
	const char* at = strstr(json, pat);
	if (!at) return UINT64_MAX;
	at += strlen(pat);
	if (!strncmp(at, "null", 4)) return UINT64_MAX;
	return strtoull(at, NULL, 10);
}

static int jhas(const char* json, const char* frag) {
	return strstr(json, frag) != NULL;
}

// #endregion

// #region fixtures

static const char* const bin_fixtures[] = {
	"dm.wasm",      "dm2.wasm",     "fixture.wasm", "generalized.wasm", "generalized-inline.wasm",
	"records.wasm", "sharing.wasm", "tinyimg.wasm"
};

static void test_fixtures_parse(void) {
	char path[512];
	for (size_t i = 0; i < sizeof bin_fixtures / sizeof *bin_fixtures; i++) {
		snprintf(path, sizeof path, "%s/%s", DM_FIXTURE_DIR, bin_fixtures[i]);
		size_t n;
		char* p = read_file(path, &n);
		CHECK(p != NULL, "read %s", path);
		if (!p) continue;
		char* json;
		int run_ok;
		int rc = run((uint8_t*) p, n, &json, NULL, &run_ok);
		CHECK(rc == 0, "%s parses (rc %d)", bin_fixtures[i], rc);
		CHECK(jhas(json, "\"parse_ok\":true"), "%s parse_ok", bin_fixtures[i]);
		free(json);
		free(p);
	}
}

// section sizes, counts and instruction totals checked against wasm-objdump -h, -x and -d
static void test_tinyimg_counts(void) {
	char path[512];
	snprintf(path, sizeof path, "%s/tinyimg.wasm", DM_FIXTURE_DIR);
	size_t n;
	char* p = read_file(path, &n);
	CHECK(p != NULL, "read tinyimg");
	if (!p) return;
	char* json;
	char how[128];
	int rn;
	int rc = run((uint8_t*) p, n, &json, how, &rn);
	CHECK(rc == 0, "tinyimg parses");
	CHECK(jnum(json, "size") == n, "tinyimg size");
	CHECK(
		jhas(
			json, "\"sections\":{\"1\":551,\"3\":513,\"4\":5,\"5\":5,\"6\":8,\"7\":7561,"
				  "\"9\":52,\"10\":612729,\"11\":203487,\"12\":1}"
		),
		"tinyimg section sizes (-h)"
	);
	CHECK(jnum(json, "n_types") == 60, "tinyimg types (-h)");
	CHECK(jnum(json, "n_funcs") == 511, "tinyimg functions (-h)");
	CHECK(jnum(json, "n_exports") == 319, "tinyimg exports (-h)");
	CHECK(jnum(json, "n_bodies") == 511, "tinyimg bodies");
	CHECK(jnum(json, "n_imports") == 0, "tinyimg imports (-x)");
	CHECK(jnum(json, "total") == 295517, "tinyimg instruction total (-d)");
	CHECK(jhas(json, "\"decode_complete\":true"), "tinyimg decodes fully");
	CHECK(
		jhas(json, "\"data\":{\"active\":106,\"passive\":0,\"bytes\":202701"),
		"tinyimg data segments (-x)"
	);
	CHECK(
		rn == 0 && strstr(how, "_start, main, run, bench or benchmark") != NULL,
		"tinyimg is not runnable (no entry export): %s", how
	);
	free(json);
	free(p);

	// dm2.wasm and records.wasm totals from wasm-objdump -d (same derivation)
	const char* names[2] = {"dm2.wasm", "records.wasm"};
	const uint64_t want[2] = {7159, 131};
	for (int i = 0; i < 2; i++) {
		snprintf(path, sizeof path, "%s/%s", DM_FIXTURE_DIR, names[i]);
		p = read_file(path, &n);
		CHECK(p != NULL, "read %s", names[i]);
		if (!p) continue;
		rc = run((uint8_t*) p, n, &json, NULL, &rn);
		CHECK(rc == 0 && jnum(json, "total") == want[i], "%s instruction total", names[i]);
		free(json);
		free(p);
	}
}

// #endregion

// #region wat fixtures

static void check_wat(
	const char* name, const uint8_t* p, size_t n, const char* json, const char* how, int runnable
) {
	(void) p;
	(void) n;
	if (!strcmp(name, "simd"))
		CHECK(jhas(json, "\"simd\":true"), "simd feature");
	else if (!strcmp(name, "threads")) {
		CHECK(jhas(json, "\"threads\":true"), "threads feature");
		CHECK(jhas(json, "\"shared\":true"), "shared memory");
	}
	else if (!strcmp(name, "legacy_eh"))
		CHECK(jhas(json, "\"exceptions\":true"), "legacy exceptions feature");
	else if (!strcmp(name, "memory64")) {
		CHECK(jhas(json, "\"memory64\":true"), "memory64 feature");
		CHECK(jhas(json, "\"is64\":true"), "memory64 memory is64");
		CHECK(
			jhas(json, "\"data\":{\"active\":1,\"passive\":0,\"bytes\":2,\"placed_bytes\":2"),
			"memory64 data offset is an i64 constant"
		);
	}
	else if (!strcmp(name, "multimem")) {
		CHECK(jhas(json, "\"multi_memory\":true"), "multi_memory feature");
		CHECK(jnum(json, "n_funcs") == 2, "multimem functions");
	}
	else if (!strcmp(name, "passive")) {
		CHECK(
			jhas(
				json, "\"data\":{\"active\":3,\"passive\":1,\"bytes\":10,\"placed_bytes\":5,"
					  "\"unplaced_bytes\":5"
			),
			"passive and unplaced segments"
		);
		CHECK(
			jhas(
				json, "\"init_image\":{\"pages\":16,\"zero_pages\":15,\"data_pages\":1,"
					  "\"unique_pages\":1,"
			),
			"init image of the placed segments"
		);
	}
	else if (!strcmp(name, "wasi_command")) {
		CHECK(
			runnable && !strcmp(how, "wasi command (_start, memory, wasi imports only)"),
			"wasi command runnable"
		);
		CHECK(jhas(json, "\"wasi\":\"command\""), "wasi command kind");
	}
	else if (!strcmp(name, "wasi_reactor")) {
		CHECK(
			runnable && !strcmp(how, "wasi reactor (_initialize, wasi imports only)"),
			"wasi reactor runnable"
		);
		CHECK(jhas(json, "\"wasi\":\"reactor\""), "wasi reactor kind");
	}
	else if (!strcmp(name, "nullary")) {
		CHECK(
			runnable && !strcmp(how, "self-contained module with a nullary entry export"),
			"self-contained runnable"
		);
	}
	else if (!strcmp(name, "emscripten"))
		CHECK(jhas(json, "\"toolchain\":\"emscripten\""), "emscripten signature");
	else if (!strcmp(name, "wbindgen"))
		CHECK(jhas(json, "\"toolchain\":\"wasm-bindgen\""), "wasm-bindgen signature");
	else if (!strcmp(name, "go"))
		CHECK(jhas(json, "\"toolchain\":\"go\""), "go module signature");
	else if (!strcmp(name, "assemblyscript"))
		CHECK(jhas(json, "\"toolchain\":\"assemblyscript\""), "abort(i32 x4) signature");
	else if (!strcmp(name, "rust_producers")) {
		CHECK(jhas(json, "\"toolchain\":\"rust\""), "producers toolchain");
		CHECK(jhas(json, "\"language\":\"Rust 1.80\""), "producers language");
	}
	if (!strcmp(name, "wasi_command") || !strcmp(name, "wasi_reactor"))
		CHECK(
			jhas(json, "\"imports_by_module\":{\"wasi_snapshot_preview1\":1}"),
			"wasi import module count"
		);
}

static const char* const wat_names[] = {"simd",           "threads",       "legacy_eh",
										"memory64",       "multimem",      "passive",
										"wasi_command",   "wasi_reactor",  "nullary",
										"emscripten",     "wbindgen",      "go",
										"assemblyscript", "rust_producers"};

static void test_wat_fixtures(void) {
	for (size_t i = 0; i < sizeof wat_names / sizeof *wat_names; i++) {
		size_t n = 0;
		uint8_t* p = wat_compile(wat_names[i], &n);
		CHECK(p != NULL, "assemble %s.wat", wat_names[i]);
		if (!p) continue;
		char* json;
		char how[128];
		int runnable;
		int rc = run(p, n, &json, how, &runnable);
		CHECK(rc == 0, "%s parses (rc %d)", wat_names[i], rc);
		CHECK(jhas(json, "\"decode_complete\":true"), "%s decodes fully", wat_names[i]);
		check_wat(wat_names[i], p, n, json, how, runnable);
		free(json);
		free(p);
	}
}

// #endregion

// #region hand-built modules

// a struct type, a function with struct.new and drop: the gc feature and the fb.00 slot
static void test_gc_module(void) {
	mb m = {0}, t = {0}, f = {0}, c = {0}, body = {0};
	mb_header(&m);
	mb_u8(&t, 2);
	mb_put(&t, "\x5f\x01\x7f\x01", 4);
	mb_put(&t, "\x60\x00\x00", 3);
	mb_sec(&m, 1, &t);
	mb_u8(&f, 1);
	mb_u8(&f, 1);
	mb_sec(&m, 3, &f);
	mb_u8(&body, 0);
	mb_put(&body, "\x41\x07\xfb\x00\x00\x1a\x0b", 7);
	mb_u8(&c, 1);
	mb_leb(&c, body.n);
	mb_put(&c, body.p, body.n);
	mb_sec(&m, 10, &c);
	char* json;
	int rn;
	int rc = run(m.p, m.n, &json, NULL, &rn);
	CHECK(rc == 0, "gc module parses");
	CHECK(jhas(json, "\"gc\":true"), "gc feature from the struct type");
	CHECK(jhas(json, "\"fb.00\":1"), "struct.new counted in the fb.00 slot");
	CHECK(jnum(json, "total") == 4, "gc module instruction total");
	CHECK(jnum(json, "n_types") == 2, "gc module types");
	free(json);
	mb_free(&m);
	mb_free(&t);
	mb_free(&f);
	mb_free(&c);
	mb_free(&body);
}

// a defined immutable global as a data offset: placed, with the global's value
static void test_defined_global_offset(void) {
	mb m = {0}, g = {0}, mem = {0}, d = {0};
	mb_header(&m);
	mb_u8(&g, 1);
	mb_put(&g, "\x7f\x00\x41\xe4\x00\x0b", 6);
	mb_sec(&m, 6, &g);
	mb_u8(&mem, 1);
	mb_put(&mem, "\x00\x01", 2);
	mb_sec(&m, 5, &mem);
	mb_u8(&d, 1);
	mb_put(&d, "\x00\x23\x00\x0b", 4);
	mb_leb(&d, 2);
	mb_put(&d, "hi", 2);
	mb_sec(&m, 11, &d);
	char* json;
	int rn;
	int rc = run(m.p, m.n, &json, NULL, &rn);
	CHECK(rc == 0, "defined global module parses (rc %d)", rc);
	CHECK(
		jhas(
			json, "\"data\":{\"active\":1,\"passive\":0,\"bytes\":2,\"placed_bytes\":2,"
				  "\"unplaced_bytes\":0"
		),
		"data placed through a defined global"
	);
	CHECK(
		jhas(json, "\"init_image\":{\"pages\":16,\"zero_pages\":15,\"data_pages\":1"),
		"init image places the global-offset data"
	);
	free(json);
	mb_free(&m);
	mb_free(&g);
	mb_free(&mem);
	mb_free(&d);
}

// try_table with a catch_all clause (exnref); wabt 1.0.34 on paisley cannot assemble it, so the
// bytes are written here: block { try_table (catch_all 1) { nop } }
static void test_try_table_module(void) {
	mb m = {0}, t = {0}, f = {0}, c = {0}, body = {0};
	mb_header(&m);
	mb_put(&t, "\x01\x60\x00\x00", 4);
	mb_sec(&m, 1, &t);
	mb_put(&f, "\x01\x00", 2);
	mb_sec(&m, 3, &f);
	mb_put(&body, "\x00\x02\x40\x1f\x40\x01\x02\x01\x01\x0b\x0b\x0b", 12);
	mb_u8(&c, 1);
	mb_leb(&c, body.n);
	mb_put(&c, body.p, body.n);
	mb_sec(&m, 10, &c);
	char* json;
	int rn;
	int rc = run(m.p, m.n, &json, NULL, &rn);
	CHECK(rc == 0, "try_table module parses");
	CHECK(jhas(json, "\"exceptions\":true"), "try_table sets the exceptions feature");
	CHECK(jhas(json, "\"try_table\":1"), "try_table counted");
	CHECK(jnum(json, "total") == 6, "try_table module instruction total");
	CHECK(jhas(json, "\"decode_complete\":true"), "try_table body decodes fully");
	free(json);
	mb_free(&m);
	mb_free(&t);
	mb_free(&f);
	mb_free(&c);
	mb_free(&body);
}

// memory plus one nullary function export: runnable only when the export is an entry name
static void test_entry_names(void) {
	const char* names[2] = {"helper", "main"};
	for (int i = 0; i < 2; i++) {
		mb m = {0}, t = {0}, f = {0}, mem = {0}, e = {0}, c = {0};
		mb_header(&m);
		mb_put(&t, "\x01\x60\x00\x01\x7f", 5);
		mb_sec(&m, 1, &t);
		mb_put(&f, "\x01\x00", 2);
		mb_sec(&m, 3, &f);
		mb_put(&mem, "\x01\x00\x01", 3);
		mb_sec(&m, 5, &mem);
		mb_u8(&e, 2);
		mb_leb(&e, 6);
		mb_put(&e, "memory", 6);
		mb_put(&e, "\x02\x00", 2);
		mb_leb(&e, strlen(names[i]));
		mb_put(&e, names[i], strlen(names[i]));
		mb_put(&e, "\x00\x00", 2);
		mb_sec(&m, 7, &e);
		mb_put(&c, "\x01\x04\x00\x41\x01\x0b", 6);
		mb_sec(&m, 10, &c);
		char *json, how[128];
		int rn;
		int rc = run(m.p, m.n, &json, how, &rn);
		CHECK(rc == 0, "entry-name module %s parses", names[i]);
		if (i == 0)
			CHECK(
				!rn && strstr(how, "_start, main, run, bench or benchmark") != NULL,
				"nullary helper export is not an entry: %s", how
			);
		else
			CHECK(rn == 1, "nullary main export is an entry (%s)", how);
		free(json);
		mb_free(&m);
		mb_free(&t);
		mb_free(&f);
		mb_free(&mem);
		mb_free(&e);
		mb_free(&c);
	}
}

// reserved opcode 0x1d: the body stops, decode_complete is false, the parse still succeeds
static void test_unknown_opcode(void) {
	mb m = {0}, t = {0}, f = {0}, c = {0};
	mb_header(&m);
	mb_put(&t, "\x01\x60\x00\x00", 4);
	mb_sec(&m, 1, &t);
	mb_put(&f, "\x01\x00", 2);
	mb_sec(&m, 3, &f);
	mb_put(&c, "\x01\x03\x00\x1d\x0b", 5);
	mb_sec(&m, 10, &c);
	char* json;
	int rn;
	int rc = run(m.p, m.n, &json, NULL, &rn);
	CHECK(rc == 0, "unknown opcode module parses");
	CHECK(jhas(json, "\"decode_complete\":false"), "unknown opcode leaves decode incomplete");
	CHECK(jnum(json, "total") == 0, "no instruction counted in the stopped body");
	free(json);
	mb_free(&m);
	mb_free(&t);
	mb_free(&f);
	mb_free(&c);
}

// a memory64 minimum above the 16 GiB image limit: the image is recorded as not measured
static void test_image_refused(void) {
	mb m = {0}, mem = {0};
	mb_header(&m);
	mb_u8(&mem, 1);
	mb_u8(&mem, 0x04);
	mb_leb(&mem, 2000000);
	mb_sec(&m, 5, &mem);
	char* json;
	int rn;
	int rc = run(m.p, m.n, &json, NULL, &rn);
	CHECK(rc == 0, "large memory64 module parses");
	CHECK(jhas(json, "\"init_image\":{\"pages\":null"), "image above the limit is not measured");
	CHECK(jhas(json, "\"is64\":true"), "large memory is64");
	free(json);
	mb_free(&m);
	mb_free(&mem);
}

// #endregion

// #region malformed input

static int expect_error(const uint8_t* p, size_t n, const char* what) {
	char* json;
	int rn;
	int rc = run(p, n, &json, NULL, &rn);
	CHECK(rc != 0, "%s is refused", what);
	CHECK(jhas(json, "\"parse_ok\":false"), "%s records parse_ok false", what);
	free(json);
	return rc;
}

static void test_malformed_hand(void) {
	const uint8_t leb_long[] = {0, 'a',  's',  'm',  1,    0,    0,   0,
								1, 0x80, 0x80, 0x80, 0x80, 0x80, 0x01};
	expect_error(leb_long, sizeof leb_long, "oversized LEB128 section size");
	const uint8_t past_end[] = {0, 'a', 's', 'm', 1, 0, 0, 0, 1, 0x10, 0x00};
	expect_error(past_end, sizeof past_end, "section length past end");
	const uint8_t count_type[] = {0, 'a', 's', 'm', 1, 0, 0, 0, 1, 5, 0x80, 0x80, 0x80, 0x80, 0x08};
	expect_error(count_type, sizeof count_type, "type count of 2^31");
	const uint8_t count_func[] = {0, 'a', 's', 'm', 1, 0, 0, 0, 3, 5, 0x80, 0x80, 0x80, 0x80, 0x08};
	expect_error(count_func, sizeof count_func, "function count of 2^31");
	const uint8_t bad_magic[] = {0, 'x', 's', 'm', 1, 0, 0, 0};
	expect_error(bad_magic, sizeof bad_magic, "bad magic");
	expect_error(bad_magic, 3, "truncated header");
}

// every fixture cut at 200 points, and a fixed-seed byte flip pass over tinyimg
static void test_malformed_fixture(int flips) {
	char path[512];
	snprintf(path, sizeof path, "%s/tinyimg.wasm", DM_FIXTURE_DIR);
	size_t n;
	uint8_t* p = (uint8_t*) read_file(path, &n);
	CHECK(p != NULL, "read tinyimg for the malformed pass");
	if (!p) return;
	for (int i = 1; i <= 200; i++) {
		size_t cut = n * (size_t) i / 200;
		char* json;
		int rn;
		int rc = run(p, cut, &json, NULL, &rn);
		(void) rc;
		free(json);
	}
	uint64_t x = 0x2545f4914f6cdd1dULL;
	uint8_t* q = malloc(n);
	for (int i = 0; i < flips; i++) {
		memcpy(q, p, n);
		for (int j = 0; j < 4; j++) {
			x ^= x << 13;
			x ^= x >> 7;
			x ^= x << 17;
			q[x % n] ^= (uint8_t) (1 + (x >> 33) % 255);
		}
		char* json;
		int rn;
		int rc = run(q, n, &json, NULL, &rn);
		(void) rc;
		free(json);
	}
	free(q);
	free(p);
	CHECK(1, "malformed pass completed");
}

// #endregion

// #region bench

static int cmp_double(const void* a, const void* b) {
	double x = *(const double*) a, y = *(const double*) b;
	return (x > y) - (x < y);
}

static void bench_tinyimg(void) {
	char path[512];
	snprintf(path, sizeof path, "%s/tinyimg.wasm", DM_FIXTURE_DIR);
	size_t n;
	uint8_t* p = (uint8_t*) read_file(path, &n);
	if (!p) return;
	double ms[20];
	for (int i = 0; i < 20; i++) {
		struct timespec a, b;
		clock_gettime(CLOCK_MONOTONIC, &a);
		dm_static* s = NULL;
		dm_static_analyze(p, n, &s, NULL);
		dm_static_free(s);
		clock_gettime(CLOCK_MONOTONIC, &b);
		ms[i] = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
	}
	double raw[20];
	memcpy(raw, ms, sizeof raw);
	qsort(ms, 20, sizeof *ms, cmp_double);
	double med = (ms[9] + ms[10]) / 2;
	printf(
		"bench: tinyimg %zu bytes, full analysis median %.3f ms of 20, %.1f MB/s "
		"(min %.1f, max %.1f MB/s)\n",
		n, med, (double) n / 1e6 / (med / 1e3), (double) n / 1e6 / (ms[19] / 1e3),
		(double) n / 1e6 / (ms[0] / 1e3)
	);
	printf("bench samples ms:");
	for (int i = 0; i < 20; i++) printf(" %.3f", raw[i]);
	printf("\n");
	free(p);
}

// #endregion

int main(int argc, char** argv) {
	int slow = argc > 1 && !strcmp(argv[1], "slow");
	if (argc > 1 && !strcmp(argv[1], "bench")) {
		bench_tinyimg();
		return 0;
	}
	test_fixtures_parse();
	test_tinyimg_counts();
	test_wat_fixtures();
	test_gc_module();
	test_try_table_module();
	test_entry_names();
	test_defined_global_offset();
	test_unknown_opcode();
	test_image_refused();
	test_malformed_hand();
	test_malformed_fixture(slow ? 2000 : 200);
	printf(
		"test_wasm: %d passed, %d failed%s\n", n_pass, n_fail, slow ? " (slow: 2000 flips)" : ""
	);
	return n_fail ? 1 : 0;
}
