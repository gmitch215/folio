#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../../src/core/engine.h"
#include "../../src/core/util.h"
#include "../../src/pipeline/instr.h"

#define FIX "tests/fixtures/instr/"
#define TMPDIR "/tmp/dm_instr_test"

static int t_n, t_f;

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		t_n++;                                                                                     \
		if (!(c)) {                                                                                \
			t_f++;                                                                                 \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
		}                                                                                          \
	} while (0)

// #region helpers

static uint8_t* slurp(const char* path, size_t* n) {
	FILE* f = fopen(path, "rb");
	if (!f) {
		fprintf(stderr, "cannot open %s\n", path);
		exit(2);
	}
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t* b = malloc((size_t) sz ? (size_t) sz : 1);
	if (fread(b, 1, (size_t) sz, f) != (size_t) sz) exit(2);
	fclose(f);
	*n = (size_t) sz;
	return b;
}

static void spit(const char* path, const uint8_t* p, size_t n) {
	FILE* f = fopen(path, "wb");
	if (!f || fwrite(p, 1, n, f) != n) {
		fprintf(stderr, "cannot write %s\n", path);
		exit(2);
	}
	fclose(f);
}

static int have(const char* cmd) {
	return system(cmd) == 0;
}

static int g_tools = -1;

static int have_wasm_tools(void) {
	if (g_tools < 0) g_tools = have("wasm-tools --version >/dev/null 2>&1");
	return g_tools;
}

static int validate(const char* name, const uint8_t* p, size_t n) {
	if (!have_wasm_tools()) return 1;
	char path[256], cmd[512];
	snprintf(path, sizeof path, "%s/%s.out.wasm", TMPDIR, name);
	spit(path, p, n);
	snprintf(cmd, sizeof cmd, "wasm-tools validate --features all %s 2>/dev/null", path);
	return have(cmd);
}

static uint64_t json_u(const char* json, const char* key) {
	char k[64];
	snprintf(k, sizeof k, "\"%s\":", key);
	const char* p = strstr(json, k);
	return p ? strtoull(p + strlen(k), NULL, 10) : (uint64_t) -1;
}

typedef struct counts {
	uint64_t funcs, imports, exports, ok;
} counts;

static int analyze(const uint8_t* p, size_t n, counts* c) {
	dm_static* s = NULL;
	dm_error e;
	dm_buf j = {0};
	int rc = dm_static_analyze(p, n, &s, &e);
	if (!s) return -1;
	dm_static_to_json(s, &j);
	dm_buf_put(&j, "\0", 1);
	c->ok = rc == 0;
	c->funcs = json_u((char*) j.p, "n_funcs");
	c->imports = json_u((char*) j.p, "n_imports");
	c->exports = json_u((char*) j.p, "n_exports");
	dm_buf_free(&j);
	dm_static_free(s);
	return rc;
}

// start and length of the content of the first section with this id (0 custom: first of that name
// when name is given)
static int find_sec(
	const uint8_t* b, size_t n, int id, const char* name, size_t* start, size_t* len
) {
	size_t p = 8;
	while (p < n) {
		int sid = b[p++];
		uint64_t size = 0;
		unsigned sh = 0;
		while (p < n) {
			uint8_t x = b[p++];
			size |= (uint64_t) (x & 0x7f) << sh;
			sh += 7;
			if (!(x & 0x80)) break;
		}
		if (size > n - p) return 0;
		if (sid == id) {
			if (!name || (size > strlen(name) && !memcmp(b + p + 1, name, strlen(name)))) {
				*start = p;
				*len = (size_t) size;
				return 1;
			}
		}
		p += (size_t) size;
	}
	return 0;
}

static int same_section(const uint8_t* a, size_t an, const uint8_t* b, size_t bn, int id) {
	size_t as, al, bs, bl;
	int fa = find_sec(a, an, id, NULL, &as, &al), fb = find_sec(b, bn, id, NULL, &bs, &bl);
	return fa && fb && al == bl && !memcmp(a + as, b + bs, al);
}

static int instrument(const char* file, uint8_t** in, size_t* n, dm_buf* out, dm_instr_info* info) {
	char path[256];
	dm_error e;
	snprintf(path, sizeof path, FIX "%s", file);
	*in = slurp(path, n);
	memset(out, 0, sizeof *out);
	return dm_wasm_instrument_access(*in, *n, out, info, &e);
}

// #endregion

// #region coredump reader (test side)

static int rd_leb(const uint8_t* b, size_t n, size_t* p, uint64_t* v, int sign) {
	uint64_t x = 0;
	unsigned sh = 0;
	uint8_t c;
	do {
		if (*p >= n || sh > 63) return 0;
		c = b[(*p)++];
		x |= (uint64_t) (c & 0x7f) << sh;
		sh += 7;
	} while (c & 0x80);
	if (sign && sh < 64 && (c & 0x40)) x |= ~0ull << sh;
	*v = x;
	return 1;
}

// copies the active data segments of one memory into dst; returns the memory size in pages from
// the memory section, or -1 when the dump does not parse
static int64_t core_memory(const uint8_t* b, size_t n, uint32_t memidx, uint8_t* dst, size_t dstn) {
	size_t p = 8, ms, ml, ds, dl;
	uint64_t cnt, v;
	int64_t pages = -1;
	if (find_sec(b, n, 5, NULL, &ms, &ml)) {
		size_t q = ms;
		if (!rd_leb(b, ms + ml, &q, &cnt, 0) || memidx >= cnt) return -1;
		for (uint32_t i = 0; i <= memidx; i++) {
			if (q >= ms + ml) return -1;
			uint8_t f = b[q++];
			if (!rd_leb(b, ms + ml, &q, &v, 0)) return -1;
			if (i == memidx) pages = (int64_t) v;
			if ((f & 1) && !rd_leb(b, ms + ml, &q, &v, 0)) return -1;
		}
	}
	if (!find_sec(b, n, 11, NULL, &ds, &dl)) return pages;
	p = ds;
	if (!rd_leb(b, ds + dl, &p, &cnt, 0)) return -1;
	for (uint64_t i = 0; i < cnt; i++) {
		uint64_t flag, mem = 0, off = 0, len;
		if (!rd_leb(b, ds + dl, &p, &flag, 0)) return -1;
		if (flag == 2 && !rd_leb(b, ds + dl, &p, &mem, 0)) return -1;
		if (flag == 1 || flag > 2 || p >= ds + dl) return -1;
		uint8_t op = b[p++];
		if (op != 0x41 && op != 0x42) return -1;
		if (!rd_leb(b, ds + dl, &p, &off, 1) || p >= ds + dl || b[p++] != 0x0b) return -1;
		if (!rd_leb(b, ds + dl, &p, &len, 0) || len > ds + dl - p) return -1;
		if (mem == memidx && off + len <= dstn) memcpy(dst + off, b + p, (size_t) len);
		p += (size_t) len;
	}
	return pages;
}

static uint64_t u64at(const uint8_t* m, size_t off) {
	uint64_t v = 0;
	for (int i = 7; i >= 0; i--) v = v << 8 | m[off + (size_t) i];
	return v;
}

// #endregion

// #region tests

static void test_access_static(void) {
	uint8_t* in;
	size_t n;
	dm_buf out;
	dm_instr_info info;
	int rc = instrument("access.wasm", &in, &n, &out, &info);
	CHECK(rc == 0);
	CHECK(info.counter_mem == 1);
	CHECK(info.helper_func == 3);
	CHECK(info.nsites == 11 && info.loads == 4 && info.stores == 5 && info.bulk == 2);
	CHECK(info.skipped == 1);
	CHECK(info.counter_pages == DM_INSTR_PAGES);

	static const struct {
		uint32_t func, key;
		uint8_t kind, bytes;
	} want[11] = {
		{0, 0x2d, DM_SITE_LOAD, 1},
		{1, 0x3a, DM_SITE_STORE, 1},
		{1, 0x39, DM_SITE_STORE, 8},
		{1, 0x38, DM_SITE_STORE, 4},
		{1, 0x35, DM_SITE_LOAD, 4},
		{2, 0x28, DM_SITE_LOAD, 4},
		{2, 0x37, DM_SITE_STORE, 8},
		{2, DM_OPKEY(0xfc, 11), DM_SITE_FILL, 0},
		{2, DM_OPKEY(0xfc, 10), DM_SITE_COPY, 0},
		{2, DM_OPKEY(0xfd, 0), DM_SITE_LOAD, 16},
		{2, DM_OPKEY(0xfd, 11), DM_SITE_STORE, 16}
	};
	for (int i = 0; i < 11 && i < (int) info.nsites; i++) {
		size_t len;
		uint32_t key = 0;
		const dm_instr_site* s = &info.sites[i];
		CHECK(s->func == want[i].func && s->kind == want[i].kind && s->bytes == want[i].bytes);
		CHECK(s->off < n && dm_wasm_instr_len(in + s->off, n - s->off, &len, &key) == 0);
		CHECK(key == want[i].key);
	}

	counts a, b;
	CHECK(analyze(in, n, &a) == 0 && analyze(out.p, out.n, &b) == 0);
	CHECK(a.ok && b.ok);
	// one export added: the counter memory, for JavaScript hosts
	CHECK(b.funcs == a.funcs + 3 && b.imports == a.imports && b.exports == a.exports + 1);
	CHECK(validate("access", out.p, out.n));
	CHECK(out.n > n);

	dm_buf_free(&out);
	dm_instr_info_free(&info);
	CHECK(info.sites == NULL && info.nsites == 0);
	free(in);
}

static void test_meta(void) {
	uint8_t* in;
	size_t n;
	dm_buf out;
	dm_instr_info info;
	int rc = instrument("meta.wasm", &in, &n, &out, &info);
	CHECK(rc == 0);
	CHECK(info.nsites == 4 && info.loads == 2 && info.stores == 1 && info.bulk == 1);
	CHECK(info.skipped == 0 && info.counter_mem == 1 && info.helper_func == 3);
	CHECK(validate("meta", out.p, out.n));

	counts a, b;
	CHECK(analyze(in, n, &a) == 0 && analyze(out.p, out.n, &b) == 0);
	CHECK(b.funcs == a.funcs + 3 && b.imports == a.imports && b.exports == a.exports + 1);

	// sections the rewriter does not touch pass through byte for byte
	static const int same[] = {2, 4, 6, 9};
	for (size_t i = 0; i < sizeof same / sizeof *same; i++)
		CHECK(same_section(in, n, out.p, out.n, same[i]));
	// the export section keeps every entry and appends __folio_counters as memory info.counter_mem
	size_t e0 = 0, el0 = 0, e1 = 0, el1 = 0;
	CHECK(find_sec(in, n, 7, NULL, &e0, &el0) && find_sec(out.p, out.n, 7, NULL, &e1, &el1));
	CHECK(
		el1 == el0 + 19 && out.p[e1] == in[e0] + 1 && !memcmp(in + e0 + 1, out.p + e1 + 1, el0 - 1)
	);
	CHECK(!memcmp(out.p + e1 + el1 - 19, "\x10__folio_counters\x02\x01", 19));
	size_t s0 = 0, l0 = 0, s1 = 0, l1 = 0;
	CHECK(find_sec(in, n, 0, "name", &s0, &l0) && find_sec(out.p, out.n, 0, "name", &s1, &l1));
	CHECK(l0 == l1 && !memcmp(in + s0, out.p + s1, l0));

	// no data segment is added: the header is written by the start function
	CHECK(find_sec(in, n, 12, NULL, &s0, &l0) && l0 == 1 && in[s0] == 1);
	CHECK(find_sec(out.p, out.n, 12, NULL, &s1, &l1) && l1 == 1 && out.p[s1] == 1);
	CHECK(
		find_sec(in, n, 11, NULL, &s0, &l0) && find_sec(out.p, out.n, 11, NULL, &s1, &l1) &&
		l0 == l1 && !memcmp(in + s0, out.p + s1, l0)
	);

	dm_buf_free(&out);
	dm_instr_info_free(&info);
	free(in);
}

static void test_import_and_multimem(void) {
	uint8_t* in;
	size_t n, s, l;
	dm_buf out;
	dm_instr_info info;
	int rc = instrument("importmem.wasm", &in, &n, &out, &info);
	CHECK(rc == 0);
	CHECK(info.counter_mem == 1 && info.nsites == 2 && info.loads == 1 && info.stores == 1);
	CHECK(!find_sec(in, n, 5, NULL, &s, &l));
	CHECK(find_sec(out.p, out.n, 5, NULL, &s, &l) && out.p[s] == 1);
	CHECK(find_sec(in, n, 11, NULL, &s, &l) == find_sec(out.p, out.n, 11, NULL, &s, &l));
	CHECK(validate("importmem", out.p, out.n));
	dm_buf_free(&out);
	dm_instr_info_free(&info);
	free(in);

	rc = instrument("multimem.wasm", &in, &n, &out, &info);
	CHECK(rc == 0);
	CHECK(info.counter_mem == 2 && info.nsites == 1 && info.loads == 1 && info.stores == 0);
	CHECK(info.bulk == 0 && info.skipped == 4);
	CHECK(validate("multimem", out.p, out.n));
	dm_buf_free(&out);
	dm_instr_info_free(&info);
	free(in);
}

static void test_bytes(void) {
	uint8_t *in, *want;
	size_t n, wn;
	dm_buf out;
	dm_instr_info info;
	CHECK(instrument("tiny.wasm", &in, &n, &out, &info) == 0);
	want = slurp(FIX "tiny.expected.wasm", &wn);
	CHECK(out.n == wn && !memcmp(out.p, want, wn < out.n ? wn : out.n));
	CHECK(info.nsites == 1 && info.sites[0].off == 0x27 && info.sites[0].bytes == 4);
	CHECK(in[info.sites[0].off] == 0x28);
	dm_buf_free(&out);
	dm_instr_info_free(&info);
	free(want);
	free(in);
}

static int refuse(const uint8_t* p, size_t n) {
	dm_buf out = {0};
	dm_instr_info info;
	dm_error e;
	int rc = dm_wasm_instrument_access(p, n, &out, &info, &e);
	dm_buf_free(&out);
	dm_instr_info_free(&info);
	return rc;
}

static void test_refusals(void) {
	static const uint8_t hdr[8] = {0, 'a', 's', 'm', 1, 0, 0, 0};
	uint8_t m[512];
	size_t k;

	CHECK(refuse(hdr, 8) == DM_ENOTSUP); // no memory
	CHECK(refuse(hdr, 4) == DM_EINVAL);  // no header
	CHECK(refuse(NULL, 0) == DM_EINVAL);

	memcpy(m, hdr, 8);
	k = 8;
	static const uint8_t mem64[] = {5, 3, 1, 4, 1};
	memcpy(m + k, mem64, sizeof mem64);
	CHECK(refuse(m, k + sizeof mem64) == DM_ENOTSUP); // memory64

	static const uint8_t pagesz[] = {5, 4, 1, 8, 1, 16};
	memcpy(m + k, pagesz, sizeof pagesz);
	CHECK(refuse(m, k + sizeof pagesz) == DM_ENOTSUP); // custom page size

	static const uint8_t strct[] = {1, 3, 1, 0x5f, 0, 5, 3, 1, 0, 1};
	memcpy(m + k, strct, sizeof strct);
	CHECK(refuse(m, k + sizeof strct) == DM_ENOTSUP); // struct type

	static const uint8_t arr[] = {1, 4, 1, 0x5e, 0x7f, 0, 5, 3, 1, 0, 1};
	memcpy(m + k, arr, sizeof arr);
	CHECK(refuse(m, k + sizeof arr) == DM_ENOTSUP); // array type

	static const uint8_t rec[] = {1, 3, 1, 0x4e, 0, 5, 3, 1, 0, 1};
	memcpy(m + k, rec, sizeof rec);
	CHECK(refuse(m, k + sizeof rec) == DM_ENOTSUP); // rec group

	static const uint8_t badleb[] = {1, 6, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 5, 3, 1, 0, 1};
	memcpy(m + k, badleb, sizeof badleb);
	CHECK(refuse(m, k + sizeof badleb) == DM_EINVAL); // type count LEB of six bytes

	static const uint8_t badsize[] = {5, 0xff, 0xff, 0xff, 0xff, 0x7f, 1, 0, 1};
	memcpy(m + k, badsize, sizeof badsize);
	CHECK(refuse(m, k + sizeof badsize) == DM_EINVAL); // section size past the end

	static const uint8_t order[] = {5, 3, 1, 0, 1, 1, 1, 0};
	memcpy(m + k, order, sizeof order);
	CHECK(refuse(m, k + sizeof order) == DM_EINVAL); // type section after memory

	static const uint8_t unk[] = {14, 1, 0};
	memcpy(m + k, unk, sizeof unk);
	CHECK(refuse(m, k + sizeof unk) == DM_EINVAL); // section id 14

	// a module: type () -> (), memory, one function, code with the given body
	static const uint8_t pre[] = {1, 4, 1, 0x60, 0, 0, 3, 2, 1, 0, 5, 3, 1, 0, 1};
	memcpy(m + k, pre, sizeof pre);
	size_t base = k + sizeof pre;

	static const uint8_t trunc2[] = {10, 5, 1, 3, 0, 0x28, 0x02};
	memcpy(m + base, trunc2, sizeof trunc2);
	CHECK(refuse(m, base + sizeof trunc2) == DM_EINVAL); // memarg cut off by the body end

	static const uint8_t cnt[] = {10, 2, 2, 0};
	memcpy(m + base, cnt, sizeof cnt);
	CHECK(refuse(m, base + sizeof cnt) == DM_EINVAL); // code count differs from function count

	static const uint8_t none[] = {10, 4, 1, 2, 0, 0x0b};
	memcpy(m + base, none, sizeof none);
	CHECK(refuse(m, base + sizeof none) == 0); // a body with no memory access still works

	static const uint8_t unkop[] = {10, 4, 1, 2, 0, 0xff};
	memcpy(m + base, unkop, sizeof unkop);
	CHECK(refuse(m, base + sizeof unkop) == DM_ENOTSUP); // opcode 0xff

	static const uint8_t trail[] = {10, 5, 1, 2, 0, 0x0b, 0x00};
	memcpy(m + base, trail, sizeof trail);
	CHECK(refuse(m, base + sizeof trail) == DM_EINVAL); // bytes after the last body

	// 49,995 declared locals and one load: the added locals would pass the 50,000 limit
	static const uint8_t big[] = {10,   14,   1, 12,   1, 0xcb, 0x86, 0x03,
								  0x7f, 0x41, 0, 0x28, 2, 0,    0x1a, 0x0b};
	memcpy(m + base, big, sizeof big);
	CHECK(refuse(m, base + sizeof big) == DM_ELIMIT);

	// the same locals without an instrumented access are left alone
	static const uint8_t bigok[] = {10, 8, 1, 6, 1, 0xcb, 0x86, 0x03, 0x7f, 0x0b};
	memcpy(m + base, bigok, sizeof bigok);
	CHECK(refuse(m, base + sizeof bigok) == 0);

	// every truncation of a real module is an error or a valid module, never a crash
	size_t an;
	uint8_t* a = slurp(FIX "access.wasm", &an);
	int bad = 0;
	for (size_t i = 0; i < an; i++) {
		int rc = refuse(a, i);
		if (rc != 0 && rc != DM_EINVAL && rc != DM_ENOTSUP) bad++;
	}
	CHECK(bad == 0);
	// every single-byte corruption is an error or an output, never a crash
	for (size_t i = 8; i < an; i++) {
		uint8_t save = a[i];
		a[i] ^= 0xa5;
		(void) refuse(a, an);
		a[i] = save;
	}
	free(a);
}

static size_t put_leb(uint8_t* p, uint64_t v) {
	size_t n = 0;
	do {
		uint8_t x = v & 0x7f;
		v >>= 7;
		p[n++] = v ? (uint8_t) (x | 0x80) : x;
	} while (v);
	return n;
}

// a module of nfunc functions, each with the given number of loads of memory 0
static uint8_t* loads_module(const uint32_t* per, uint32_t nfunc, size_t* outn) {
	static const uint8_t pre[] = {0, 'a', 's', 'm', 1, 0, 0, 0, 1, 4, 1, 0x60, 0, 0, 5, 3, 1, 0, 1};
	static const uint8_t ins[6] = {0x41, 0, 0x28, 2, 0, 0x1a};
	dm_buf code = {0}, m = {0};
	uint8_t tmp[16];
	dm_buf_put(&code, tmp, put_leb(tmp, nfunc));
	for (uint32_t f = 0; f < nfunc; f++) {
		size_t bodyn = 2 + 6 * (size_t) per[f];
		dm_buf_put(&code, tmp, put_leb(tmp, bodyn));
		dm_buf_put(&code, "\0", 1);
		for (uint32_t i = 0; i < per[f]; i++) dm_buf_put(&code, ins, 6);
		dm_buf_put(&code, "\x0b", 1);
	}
	dm_buf_put(&m, pre, 14);
	dm_buf_put(&m, "\x03", 1);
	size_t cl = put_leb(tmp, nfunc);
	dm_buf_put(&m, tmp + 8, put_leb(tmp + 8, cl + nfunc));
	dm_buf_put(&m, tmp, cl);
	for (uint32_t f = 0; f < nfunc; f++) dm_buf_put(&m, "\0", 1);
	dm_buf_put(&m, pre + 14, 5);
	dm_buf_put(&m, "\x0a", 1);
	dm_buf_put(&m, tmp, put_leb(tmp, code.n));
	dm_buf_put(&m, code.p, code.n);
	dm_buf_free(&code);
	*outn = m.n;
	return m.p;
}

static int contains(const uint8_t* p, size_t n, const uint8_t* want, size_t wn) {
	for (size_t i = 0; i + wn <= n; i++)
		if (!memcmp(p + i, want, wn)) return 1;
	return 0;
}

// CAP + 3 loads over 129 functions: the sites past the cap share one counter, the header says so
static void test_site_cap(void) {
	uint32_t per[129];
	for (int i = 0; i < 128; i++) per[i] = DM_INSTR_SITE_CAP / 128;
	per[128] = 3;
	size_t n;
	uint8_t* m = loads_module(per, 129, &n);
	const uint32_t k = DM_INSTR_SITE_CAP + 3;
	dm_buf out = {0};
	dm_instr_info info;
	dm_error e;
	int rc = dm_wasm_instrument_access(m, n, &out, &info, &e);
	CHECK(rc == 0);
	if (rc == 0) {
		CHECK(info.nsites == k && info.loads == k && info.counter_pages == DM_INSTR_PAGES);
		CHECK(info.sites[k - 1].func == 128 && info.sites[k - 1].off == n - 5);
		// the start function stores nsites (sleb 0x100003) and the sites past the cap (3)
		static const uint8_t want_n[] = {0x41, 0x00, 0x42, 0x83, 0x80, 0xc0, 0x00,
										 0x37, 0x43, 0x01, 0x80, 0x80, 0x80, 0x08};
		static const uint8_t want_p[] = {0x41, 0x00, 0x42, 0x03, 0x37, 0x43,
										 0x01, 0x88, 0x80, 0x80, 0x08, 0x0b};
		CHECK(contains(out.p, out.n, want_n, sizeof want_n));
		CHECK(contains(out.p, out.n, want_p, sizeof want_p));
		CHECK(validate("cap", out.p, out.n));
	}
	dm_buf_free(&out);
	dm_instr_info_free(&info);
	free(m);

	// a body that grows past the function size limit is refused
	uint32_t one = 160000;
	m = loads_module(&one, 1, &n);
	CHECK(refuse(m, n) == DM_ELIMIT);
	free(m);
}

static void test_instr_len(void) {
	static const struct {
		uint8_t b[24];
		size_t n;
		int rc;
		size_t len;
		uint32_t key;
	} c[] = {
		{{0x28, 0x02, 0x08}, 3, 0, 3, 0x28},
		{{0x41, 0x80, 0x01}, 3, 0, 3, 0x41},
		{{0xfc, 0x08, 0x00, 0x00}, 4, 0, 4, DM_OPKEY(0xfc, 8)},
		{{0xfc, 0x0b, 0x00}, 3, 0, 3, DM_OPKEY(0xfc, 11)},
		{{0xfd, 0x0c, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16},
		 18,
		 0,
		 18,
		 DM_OPKEY(0xfd, 12)},
		{{0xfd, 0x5c, 0x02, 0x00}, 4, 0, 4, DM_OPKEY(0xfd, 92)},
		{{0xfd, 0x54, 0x00, 0x00, 0x03}, 5, 0, 5, DM_OPKEY(0xfd, 84)},
		{{0xfe, 0x10, 0x02, 0x00}, 4, 0, 4, DM_OPKEY(0xfe, 0x10)},
		{{0x28, 0x42, 0x01, 0x00}, 4, 0, 4, 0x28}, // memory index 1 in the memarg
		{{0x0e, 0x02, 0x00, 0x01, 0x02}, 5, 0, 5, 0x0e},
		{{0x02, 0x05}, 2, 0, 2, 0x02}, // block type index with no type section in sight
		{{0x0b}, 1, 0, 1, 0x0b},
		{{0x28, 0x02}, 2, DM_EINVAL, 0, 0},
		{{0xfc}, 1, DM_EINVAL, 0, 0},
		{{0x41, 0x80}, 2, DM_EINVAL, 0, 0},
		{{0x0e, 0xff, 0xff, 0x7f}, 4, DM_EINVAL, 0, 0}, // br_table count beyond the bytes
		{{0xff}, 1, DM_ENOTSUP, 0, 0},
		{{0xfc, 0x7f}, 2, DM_ENOTSUP, 0, 0},
	};
	for (size_t i = 0; i < sizeof c / sizeof *c; i++) {
		size_t len = 0;
		uint32_t key = 0;
		int rc = dm_wasm_instr_len(c[i].b, c[i].n, &len, &key);
		CHECK(rc == c[i].rc);
		if (!rc) CHECK(len == c[i].len && key == c[i].key);
	}
	CHECK(dm_wasm_instr_len(c[0].b, 0, &(size_t){0}, &(uint32_t){0}) == DM_EINVAL);
}

static int run_wasmtime(const char* wt, const char* wasm, const char* core) {
	char cmd[1024];
	spit(core, (const uint8_t*) "", 0);
	snprintf(
		cmd, sizeof cmd, "%s run -C cache=n -D coredump=%s --invoke run %s >/dev/null 2>&1", wt,
		core, wasm
	);
	int rc = system(cmd);
	(void) rc;
	struct stat st;
	return stat(core, &st) == 0 && st.st_size > 0;
}

static void test_wasmtime(void) {
	char wt[512];
	const char* home = getenv("HOME");
	snprintf(wt, sizeof wt, "%s/.wasmtime/bin/wasmtime", home ? home : "");
	struct stat st;
	if (stat(wt, &st)) {
		printf("wasmtime check skipped\n");
		return;
	}
	uint8_t* in;
	size_t n;
	dm_buf out;
	dm_instr_info info;
	CHECK(instrument("access.wasm", &in, &n, &out, &info) == 0);
	char inst[256], core_i[256], core_o[256];
	snprintf(inst, sizeof inst, "%s/access.inst.wasm", TMPDIR);
	snprintf(core_i, sizeof core_i, "%s/access.inst.core", TMPDIR);
	snprintf(core_o, sizeof core_o, "%s/access.orig.core", TMPDIR);
	spit(inst, out.p, out.n);
	CHECK(run_wasmtime(wt, inst, core_i));
	CHECK(run_wasmtime(wt, FIX "access.wasm", core_o));

	size_t cn, on;
	uint8_t *ci = slurp(core_i, &cn), *co = slurp(core_o, &on);
	size_t csz = (size_t) info.counter_pages * 65536;
	uint8_t *ctr = calloc(csz, 1), *m0i = calloc(16 * 65536, 1), *m0o = calloc(16 * 65536, 1);
	int64_t pg = core_memory(ci, cn, info.counter_mem, ctr, csz);
	CHECK(pg == (int64_t) info.counter_pages);
	CHECK(core_memory(ci, cn, 0, m0i, 16 * 65536) == 16);
	CHECK(core_memory(co, on, 0, m0o, 16 * 65536) == 16);
	CHECK(!memcmp(m0i, m0o, 16 * 65536)); // the guest's own memory is unchanged by the rewrite

	static const struct {
		uint32_t page, n;
	} reads[] = {{1, 100}, {6, 1}, {8, 1}, {14, 1}, {15, 1}},
	  writes[] = {{2, 50}, {3, 1}, {4, 1}, {5, 1}, {7, 1}, {10, 1}, {11, 1}, {12, 1}};
	uint64_t rsum = 0, wsum = 0, want_r = 0, want_w = 0;
	for (uint32_t i = 0; i < (1u << 20); i++) {
		rsum += u64at(ctr, DM_INSTR_READS + 8u * i);
		wsum += u64at(ctr, DM_INSTR_WRITES + 8u * i);
	}
	for (size_t i = 0; i < sizeof reads / sizeof *reads; i++) {
		CHECK(u64at(ctr, DM_INSTR_READS + 8u * reads[i].page) == reads[i].n);
		want_r += reads[i].n;
	}
	for (size_t i = 0; i < sizeof writes / sizeof *writes; i++) {
		CHECK(u64at(ctr, DM_INSTR_WRITES + 8u * writes[i].page) == writes[i].n);
		want_w += writes[i].n;
	}
	CHECK(rsum == want_r && wsum == want_w); // nothing counted on any other page, atomics skipped
	CHECK(u64at(ctr, DM_INSTR_READS + 8u * 9) == 0 && u64at(ctr, DM_INSTR_WRITES + 8u * 13) == 0);

	static const uint64_t site_n[11] = {1, 0, 1, 1, 1, 100, 50, 1, 1, 1, 1};
	for (int i = 0; i < 11; i++) CHECK(u64at(ctr, DM_INSTR_SITES + 8u * (uint32_t) i) == site_n[i]);
	CHECK(u64at(ctr, DM_INSTR_HDR) == 11 && u64at(ctr, DM_INSTR_HDR + 8) == 0);

	free(ctr);
	free(m0i);
	free(m0o);
	free(ci);
	free(co);
	dm_buf_free(&out);
	dm_instr_info_free(&info);
	free(in);

	// memory 1 accesses and bulk ops on it are left alone; only the memory 0 load counts
	CHECK(instrument("multimem.wasm", &in, &n, &out, &info) == 0);
	snprintf(inst, sizeof inst, "%s/multimem.inst.wasm", TMPDIR);
	snprintf(core_i, sizeof core_i, "%s/multimem.inst.core", TMPDIR);
	spit(inst, out.p, out.n);
	CHECK(run_wasmtime(wt, inst, core_i));
	ci = slurp(core_i, &cn);
	csz = (size_t) info.counter_pages * 65536;
	ctr = calloc(csz, 1);
	CHECK(core_memory(ci, cn, info.counter_mem, ctr, csz) == (int64_t) info.counter_pages);
	CHECK(u64at(ctr, DM_INSTR_READS + 8u) == 1 && u64at(ctr, DM_INSTR_SITES) == 1);
	rsum = wsum = 0;
	for (uint32_t i = 0; i < (1u << 20); i++) {
		rsum += u64at(ctr, DM_INSTR_READS + 8u * i);
		wsum += u64at(ctr, DM_INSTR_WRITES + 8u * i);
	}
	CHECK(rsum == 1 && wsum == 0);
	free(ctr);
	free(ci);
	dm_buf_free(&out);
	dm_instr_info_free(&info);
	free(in);
}

// #endregion

// #region planted access trace

_Static_assert(
	DM_INSTR_TICK >= DM_INSTR_SITES + 8u * (DM_INSTR_SITE_CAP + 1u), "ring after the sites"
);
_Static_assert((DM_INSTR_SAMPLE_EVERY & (DM_INSTR_SAMPLE_EVERY - 1)) == 0, "sample period is 2^k");
_Static_assert((DM_INSTR_TRACE_CAP & (DM_INSTR_TRACE_CAP - 1)) == 0, "trace capacity is 2^k");

static size_t put_sleb(uint8_t* p, int64_t v) {
	size_t n = 0;
	for (;;) {
		uint8_t x = v & 0x7f;
		v >>= 7;
		int done = (v == 0 && !(x & 0x40)) || (v == -1 && (x & 0x40));
		p[n++] = done ? x : (uint8_t) (x | 0x80);
		if (done) return n;
	}
}

static uint32_t u32at(const uint8_t* m, size_t off) {
	return (uint32_t) u64at(m, off) & 0xffffffffu;
}

// run(): one i32 load or store on memory 0 per access, in the given order, then a trap (coredump)
static uint8_t* access_module(const uint32_t* addr, const uint8_t* wr, uint32_t n, size_t* outn) {
	static const uint8_t head[] = {0, 'a', 's', 'm', 1, 0, 0, 0, 1, 4, 1, 0x60, 0,   0,   3, 2,
								   1, 0,   5,   3,   1, 0, 1, 7, 7, 1, 3, 'r',  'u', 'n', 0, 0};
	dm_buf body = {0}, m = {0};
	uint8_t tmp[16];
	dm_buf_put(&body, "\0", 1);
	for (uint32_t i = 0; i < n; i++) {
		tmp[0] = 0x41;
		dm_buf_put(&body, tmp, 1 + put_sleb(tmp + 1, addr[i]));
		if (wr[i])
			dm_buf_put(&body, "\x41\x00\x36\x02\x00", 5);
		else
			dm_buf_put(&body, "\x28\x02\x00\x1a", 4);
	}
	dm_buf_put(&body, "\x00\x0b", 2);
	uint8_t bl[16], sl[16];
	size_t nbl = put_leb(bl, body.n);
	dm_buf_put(&m, head, sizeof head);
	dm_buf_put(&m, "\x0a", 1);
	dm_buf_put(&m, sl, put_leb(sl, 1 + nbl + body.n));
	dm_buf_put(&m, "\x01", 1);
	dm_buf_put(&m, bl, nbl);
	dm_buf_put(&m, body.p, body.n);
	dm_buf_free(&body);
	*outn = m.n;
	return m.p;
}

static void test_trace_planted(void) {
	char wt[512];
	const char* home = getenv("HOME");
	snprintf(wt, sizeof wt, "%s/.wasmtime/bin/wasmtime", home ? home : "");
	struct stat st;
	if (stat(wt, &st)) {
		printf("trace check skipped\n");
		return;
	}
	enum
	{
		NA = 200
	};
	uint32_t addr[NA], preads[16] = {0}, pwrites[16] = {0};
	uint8_t wr[NA];
	for (uint32_t i = 0; i < NA; i++) {
		uint32_t pg = (i * 7) % 16;
		addr[i] = pg * 4096 + (i * 8) % 4000;
		wr[i] = i % 5 == 0;
		if (wr[i])
			pwrites[pg]++;
		else
			preads[pg]++;
	}
	size_t n;
	uint8_t* m = access_module(addr, wr, NA, &n);
	dm_buf out = {0};
	dm_instr_info info;
	dm_error e;
	CHECK(dm_wasm_instrument_access(m, n, &out, &info, &e) == 0);
	char inst[256], core[256];
	snprintf(inst, sizeof inst, "%s/trace.inst.wasm", TMPDIR);
	snprintf(core, sizeof core, "%s/trace.inst.core", TMPDIR);
	spit(inst, out.p, out.n);
	CHECK(run_wasmtime(wt, inst, core));
	size_t cn;
	uint8_t* ci = slurp(core, &cn);
	size_t csz = (size_t) DM_INSTR_PAGES * 65536;
	uint8_t* ctr = calloc(csz, 1);
	CHECK(info.counter_pages == DM_INSTR_PAGES);
	CHECK(core_memory(ci, cn, info.counter_mem, ctr, csz) == (int64_t) DM_INSTR_PAGES);
	CHECK(u64at(ctr, DM_INSTR_TICK) == NA);
	CHECK(u64at(ctr, DM_INSTR_HEAD) == NA / DM_INSTR_SAMPLE_EVERY);
	for (uint32_t p = 0; p < 16; p++) {
		CHECK(u64at(ctr, DM_INSTR_READS + 8u * p) == preads[p]);
		CHECK(u64at(ctr, DM_INSTR_WRITES + 8u * p) == pwrites[p]);
	}
	// the accesses numbered 64, 128 and 192 (1-based) are the samples, in order
	uint32_t k = 0;
	for (uint32_t i = DM_INSTR_SAMPLE_EVERY - 1; i < NA; i += DM_INSTR_SAMPLE_EVERY, k++) {
		uint32_t want = (addr[i] >> 12) | (wr[i] ? 0x80000000u : 0);
		CHECK(u32at(ctr, DM_INSTR_TRACE + 4u * k) == want);
	}
	CHECK(u32at(ctr, DM_INSTR_TRACE + 4u * k) == 0);

	free(ctr);
	free(ci);
	dm_buf_free(&out);
	dm_instr_info_free(&info);
	free(m);
}

// #region working-set regions

// reference model of the regions: the same definitions, one access at a time
typedef struct wsm {
	uint8_t *pb, *lb;
	uint64_t *pt, *bt;
	uint64_t h[4][DM_WS_BUCKETS][2];
	uint64_t tick;
} wsm;

static void wsm_init(wsm* m) {
	memset(m, 0, sizeof *m);
	m->pb = calloc(128u << 10, 1);
	m->lb = calloc(8u << 20, 1);
	m->pt = calloc(1u << 20, 8);
	m->bt = calloc(1u << 16, 8);
}

static void wsm_free(wsm* m) {
	free(m->pb);
	free(m->lb);
	free(m->pt);
	free(m->bt);
}

static void wsm_bit(uint8_t* bm, uint32_t i) {
	bm[i >> 3] |= (uint8_t) (1u << (i & 7));
}

static void wsm_datum(wsm* m, uint64_t* tab, uint32_t idx, int g) {
	uint64_t last = tab[idx], v = last ? m->tick - last : m->tick;
	tab[idx] = m->tick;
	if (!v) return;
	int b = 63 - __builtin_clzll(v);
	m->h[g * 2 + !last][b][0]++;
	m->h[g * 2 + !last][b][1] += v;
}

static void wsm_note(wsm* m, uint32_t ea, uint32_t w) {
	uint32_t e2 = ea + w - 1;
	wsm_bit(m->pb, ea >> 12);
	wsm_bit(m->pb, e2 >> 12);
	wsm_bit(m->lb, ea >> 6);
	wsm_bit(m->lb, e2 >> 6);
	wsm_datum(m, m->pt, ea >> 12, 0);
	wsm_datum(m, m->bt, ea >> 16, 1);
}

static void wsm_access(wsm* m, uint32_t ea, uint32_t w) {
	m->tick++;
	wsm_note(m, ea, w);
}

static void wsm_range(wsm* m, uint32_t addr, uint32_t len) {
	if (!len) return;
	m->tick++;
	uint32_t e = addr + len - 1;
	if (e < addr) e = 0xffffffffu;
	for (uint32_t l = addr >> 6; l <= e >> 6; l++) wsm_note(m, l << 6, 1);
}

// counts the cells where the dump differs from the model; 0 means every region is exact
static int wsm_diff(const wsm* m, const uint8_t* ctr) {
	int bad = 0;
	bad += memcmp(ctr + DM_WS_PAGEBITS, m->pb, 128u << 10) != 0;
	bad += memcmp(ctr + DM_WS_LINEBITS, m->lb, 8u << 20) != 0;
	for (uint32_t i = 0; i < (1u << 20); i++)
		bad += u64at(ctr, DM_WS_PAGETICK + 8u * i) != m->pt[i];
	for (uint32_t i = 0; i < (1u << 16); i++)
		bad += u64at(ctr, DM_WS_BLOCKTICK + 8u * i) != m->bt[i];
	for (uint32_t k = 0; k < 4; k++)
		for (uint32_t b = 0; b < DM_WS_BUCKETS; b++)
			for (uint32_t j = 0; j < 2; j++)
				bad += u64at(ctr, DM_WS_HIST + k * DM_WS_HIST_SIZE + 16u * b + 8u * j) !=
					   m->h[k][b][j];
	bad += u64at(ctr, DM_WS_TICK) != m->tick;
	bad += u64at(ctr, DM_INSTR_WS_FLAG) != 1;
	return bad;
}

// rewrites mod with the option on or off, runs it to its trap and returns the counter memory
static uint8_t* run_ws(
	const uint8_t* mod, size_t n, int ws, const char* tag, size_t* csz, int* ok
) {
	char wt[512], inst[256], core[256];
	const char* home = getenv("HOME");
	snprintf(wt, sizeof wt, "%s/.wasmtime/bin/wasmtime", home ? home : "");
	snprintf(inst, sizeof inst, "%s/%s.wasm", TMPDIR, tag);
	snprintf(core, sizeof core, "%s/%s.core", TMPDIR, tag);
	dm_buf out = {0};
	dm_instr_info info;
	dm_error e;
	dm_instr_opts o = {.ws = ws};
	*ok = 0;
	if (dm_wasm_instrument_access_opts(mod, n, &out, &info, &o, &e)) return NULL;
	spit(inst, out.p, out.n);
	*csz = (size_t) info.counter_pages * 65536;
	int valid = validate(tag, out.p, out.n);
	dm_buf_free(&out);
	if (!run_wasmtime(wt, inst, core)) return NULL;
	size_t cn;
	uint8_t *ci = slurp(core, &cn), *ctr = calloc(*csz, 1);
	*ok = valid && core_memory(ci, cn, info.counter_mem, ctr, *csz) == (int64_t) info.counter_pages;
	free(ci);
	dm_instr_info_free(&info);
	return ctr;
}

static int have_wasmtime(void) {
	char wt[512];
	struct stat st;
	const char* home = getenv("HOME");
	snprintf(wt, sizeof wt, "%s/.wasmtime/bin/wasmtime", home ? home : "");
	return stat(wt, &st) == 0;
}

// the default regions read the same with the option on or off; only the layout flag differs
static void same_default_regions(const uint8_t* off, const uint8_t* on) {
	uint8_t* copy = malloc(DM_INSTR_BYTES);
	memcpy(copy, on, DM_INSTR_BYTES);
	CHECK(u64at(copy, DM_INSTR_WS_FLAG) == 1 && u64at(off, DM_INSTR_WS_FLAG) == 0);
	memset(copy + DM_INSTR_WS_FLAG, 0, 8);
	CHECK(!memcmp(copy, off, DM_INSTR_BYTES));
	free(copy);
}

static void test_ws_fixture(const char* file, int bulk_only) {
	if (!have_wasmtime()) {
		printf("working-set check skipped\n");
		return;
	}
	size_t n, c0, c1;
	int ok0, ok1;
	char path[256];
	snprintf(path, sizeof path, FIX "%s", file);
	uint8_t* mod = slurp(path, &n);
	uint8_t *off = run_ws(mod, n, 0, "ws.off", &c0, &ok0),
			*on = run_ws(mod, n, 1, "ws.on", &c1, &ok1);
	CHECK(off && on && ok0 && ok1);
	if (!off || !on) {
		free(mod);
		free(off);
		free(on);
		return;
	}
	same_default_regions(off, on);
	wsm m;
	wsm_init(&m);
	if (bulk_only) {
		wsm_range(&m, 100, 10000);
		wsm_access(&m, 5000, 4);
		wsm_range(&m, 100, 300);
		wsm_range(&m, 70000, 300);
		wsm_range(&m, 0, 0);
		wsm_access(&m, 131071, 1);
		wsm_access(&m, 65535, 2);
	}
	else {
		for (int i = 0; i < 100; i++) wsm_access(&m, 4096, 4);
		for (int i = 0; i < 50; i++) wsm_access(&m, 8192, 8);
		wsm_range(&m, 12288, 12288);
		wsm_range(&m, 24576, 4096);
		wsm_range(&m, 28672, 4096);
		wsm_access(&m, 32768, 16);
		wsm_access(&m, 40960, 16);
		wsm_access(&m, 61440, 1);
		wsm_access(&m, 49152, 8);
		wsm_access(&m, 45056, 4);
		wsm_access(&m, 57344, 4);
	}
	CHECK(wsm_diff(&m, on) == 0);
	wsm_free(&m);
	free(mod);
	free(off);
	free(on);
}

// 3000 planted accesses with line and page crossings, repeats and a far block
static void test_ws_planted(void) {
	if (!have_wasmtime()) return;
	enum
	{
		NA = 3000
	};
	static uint32_t addr[NA];
	static uint8_t wr[NA];
	uint32_t x = 12345;
	for (uint32_t i = 0; i < NA; i++) {
		x = x * 1664525u + 1013904223u;
		uint32_t kind = (x >> 28) & 7;
		uint32_t pg = kind < 3 ? (x >> 8) % 6 : kind < 6 ? (x >> 8) % 40 : 100 + (x >> 8) % 700;
		uint32_t off = (x & 1) ? 4096 - 4 + (x >> 3) % 4 : (x >> 4) % 4093; // some cross the page
		if ((x >> 20) % 5 == 0) off = 60 + (x >> 5) % 4;                    // and some a line
		addr[i] = pg * 4096 + off;
		wr[i] = (x >> 17) % 3 == 0;
	}
	size_t n, csz;
	int ok;
	uint8_t* mod = access_module(addr, wr, NA, &n);
	CHECK(mod[22] == 1); // the memory section's minimum, raised to 64 pages
	mod[22] = 64;
	uint8_t* on = run_ws(mod, n, 1, "ws.planted", &csz, &ok);
	CHECK(on && ok);
	if (on) {
		wsm m;
		wsm_init(&m);
		for (uint32_t i = 0; i < NA; i++) wsm_access(&m, addr[i], 4);
		CHECK(wsm_diff(&m, on) == 0);
		CHECK(u64at(on, DM_WS_TICK) == NA && u64at(on, DM_INSTR_TICK) == NA);
		wsm_free(&m);
	}
	free(on);
	free(mod);
}

// the rewriter without the option is the rewriter before the option: output sha256 of the fixtures
// as the engine built before this change produced them
static void test_ws_off_identical(void) {
	static const struct {
		const char *file, *sha;
	} gold[] = {
		{"access.wasm", "5a332f16ec23d57dbe11b1e148b5897deba56c9fda0e280edc54d411e63d0da3"},
		{"meta.wasm", "346265aa577095f09fb0f4207d7ef9d9c73b35103e2345f9612055ab7f74a546"},
		{"importmem.wasm", "e2e9ef2b8047eb366d92759d8ae5d73a4a1ad147545af5980047296f1a5ebe19"},
		{"multimem.wasm", "04f2b008f7958f55a41dc2b1996f7a6ae0f8e79f4a89e6c57e8561e873d96867"},
		{"tiny.wasm", "791dfb226df2540f8a8750ba81487a1fbf9cc5031cf7216cdc912417402d2237"},
	};
	for (size_t i = 0; i < sizeof gold / sizeof *gold; i++) {
		uint8_t* in;
		size_t n;
		dm_buf out = {0}, out2 = {0}, outw = {0};
		dm_instr_info info, info2;
		dm_error e;
		dm_instr_opts zero = {0}, on = {.ws = 1};
		char hex[65], path[256];
		snprintf(path, sizeof path, FIX "%s", gold[i].file);
		in = slurp(path, &n);
		CHECK(dm_wasm_instrument_access(in, n, &out, &info, &e) == 0);
		dm_sha256_hex(out.p, out.n, hex);
		CHECK(!strcmp(hex, gold[i].sha));
		CHECK(dm_wasm_instrument_access_opts(in, n, &out2, &info2, &zero, &e) == 0);
		CHECK(out.n == out2.n && !memcmp(out.p, out2.p, out.n));
		CHECK(info.counter_pages == DM_INSTR_PAGES || info.counter_mem == 2);
		dm_buf_free(&out2);
		dm_instr_info_free(&info2);
		// the option changes the output and adds the working-set pages
		dm_instr_info infow;
		CHECK(dm_wasm_instrument_access_opts(in, n, &outw, &infow, &on, &e) == 0);
		CHECK(outw.n > out.n && infow.counter_pages == DM_WS_PAGES && infow.nsites == info.nsites);
		CHECK(validate("ws.fixture", outw.p, outw.n));
		dm_buf_free(&out);
		dm_buf_free(&outw);
		dm_instr_info_free(&info);
		dm_instr_info_free(&infow);
		free(in);
	}
}

_Static_assert(DM_WS_PAGEBITS == DM_INSTR_BYTES, "working-set regions follow the default ones");
_Static_assert(DM_WS_BYTES > DM_WS_TICK && DM_WS_PAGES * 65536u >= DM_WS_BYTES, "pages cover them");
_Static_assert((DM_WS_LINEBITS % 64u) == 0 && (DM_WS_PAGETICK % 64u) == 0, "regions are aligned");

// #endregion

// wasmparser refuses more than 100000 data segments; the rewriter must not add one past that
static uint8_t* data_limit_module(uint32_t nseg, size_t* outn) {
	static const uint8_t pre[] = {0,  'a', 's', 'm', 1,    0, 0,    0, 1, 4,    1,   0x60,
								  0,  0,   3,   2,   1,    0, 5,    3, 1, 0,    2,   10,
								  10, 1,   8,   0,   0x41, 0, 0x28, 2, 0, 0x1a, 0x0b};
	dm_buf segs = {0}, m = {0};
	uint8_t a[16], b[16];
	for (uint32_t i = 0; i < nseg; i++) {
		dm_buf_put(&segs, "\x00\x41", 2);
		dm_buf_put(&segs, a, put_sleb(a, i));
		dm_buf_put(&segs, "\x0b\x01\x58", 3);
	}
	size_t cl = put_leb(a, nseg);
	size_t sl = put_leb(b, cl + segs.n);
	dm_buf_put(&m, pre, sizeof pre);
	dm_buf_put(&m, "\x0b", 1);
	dm_buf_put(&m, b, sl);
	dm_buf_put(&m, a, cl);
	dm_buf_put(&m, segs.p, segs.n);
	dm_buf_free(&segs);
	*outn = m.n;
	return m.p;
}

static void test_data_limit(void) {
	size_t n;
	uint8_t* m = data_limit_module(100000, &n);
	dm_buf out = {0};
	dm_instr_info info;
	dm_error e;
	int rc = dm_wasm_instrument_access(m, n, &out, &info, &e);
	CHECK(rc == 0);
	size_t s = 0, l = 0, p = 0;
	uint64_t cnt = 0;
	CHECK(find_sec(out.p, out.n, 11, NULL, &s, &l));
	p = s;
	CHECK(rd_leb(out.p, out.n, &p, &cnt, 0) && cnt == 100000);

	char wt[512];
	const char* home = getenv("HOME");
	snprintf(wt, sizeof wt, "%s/.wasmtime/bin/wasmtime", home ? home : "");
	struct stat st;
	if (rc == 0 && !stat(wt, &st)) {
		char path[256], cmd[1024];
		snprintf(path, sizeof path, "%s/data_limit.wasm", TMPDIR);
		spit(path, out.p, out.n);
		snprintf(
			cmd, sizeof cmd, "%s compile -o %s/data_limit.cwasm %s >/dev/null 2>&1", wt, TMPDIR,
			path
		);
		CHECK(system(cmd) == 0);
	}
	dm_buf_free(&out);
	dm_instr_info_free(&info);
	free(m);
}

// a module with its own start function keeps it: the header writer becomes the start and calls the
// original one last
static void test_own_start(void) {
	static const uint8_t mod[] = {0, 'a', 's', 'm',  1,    0, 0,    0, 1,    4, 1, 0x60, 0,  0,
								  3, 2,   1,   0,    5,    3, 1,    0, 1,    8, 1, 0,    10, 12,
								  1, 10,  0,   0x41, 0xc0, 0, 0x41, 7, 0x36, 2, 0, 0x0b};
	dm_buf out = {0};
	dm_instr_info info;
	dm_error e;
	int rc = dm_wasm_instrument_access(mod, sizeof mod, &out, &info, &e);
	CHECK(rc == 0 && info.nsites == 1);
	size_t s = 0, l = 0, p = 0;
	uint64_t start = 0;
	CHECK(find_sec(out.p, out.n, 8, NULL, &s, &l));
	p = s;
	CHECK(rd_leb(out.p, out.n, &p, &start, 0) && start != 0 && start == 3);
	size_t cs = 0, cl = 0;
	CHECK(find_sec(out.p, out.n, 10, NULL, &cs, &cl));
	// the original body has no call; the new start ends with call 0 then end
	CHECK(!contains(mod, sizeof mod, (const uint8_t*) "\x10\x00\x0b", 3));
	CHECK(contains(out.p + cs, cl, (const uint8_t*) "\x10\x00\x0b", 3));
	char wt[512];
	const char* home = getenv("HOME");
	snprintf(wt, sizeof wt, "%s/.wasmtime/bin/wasmtime", home ? home : "");
	struct stat st;
	if (rc == 0 && !stat(wt, &st)) {
		char path[256], cmd[1024];
		snprintf(path, sizeof path, "%s/own_start.wasm", TMPDIR);
		spit(path, out.p, out.n);
		snprintf(
			cmd, sizeof cmd, "%s compile -o %s/own_start.cwasm %s >/dev/null 2>&1", wt, TMPDIR, path
		);
		CHECK(system(cmd) == 0);
	}
	dm_buf_free(&out);
	dm_instr_info_free(&info);
}

// #endregion

int main(void) {
	mkdir(TMPDIR, 0775);
	test_access_static();
	test_meta();
	test_import_and_multimem();
	test_bytes();
	test_instr_len();
	test_refusals();
	test_site_cap();
	test_wasmtime();
	test_trace_planted();
	test_ws_off_identical();
	test_ws_fixture("access.wasm", 0);
	test_ws_fixture("wsbulk.wasm", 1);
	test_ws_planted();
	test_data_limit();
	test_own_start();
	printf(
		"test_instr: %d checks, %d failed%s\n", t_n, t_f,
		have_wasm_tools() ? "" : " (wasm-tools not found, validation skipped)"
	);
	return t_f ? 1 : 0;
}
