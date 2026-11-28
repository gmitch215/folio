#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "dsl.h"

static int t_n, t_f;

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		t_n++;                                                                                     \
		if (!(c)) {                                                                                \
			t_f++;                                                                                 \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
		}                                                                                          \
	} while (0)

static dm_rng rg;

static uint32_t rnd(void) {
	return (uint32_t) (dm_rng_next(&rg) >> 32);
}

// structured pages: ramps, image rows, struct arrays, pointers, counters, text, noise
static void gen_page(uint8_t* p, int kind, int stride, int chan) {
	switch (kind % 8) {
		case 0:
			for (int i = 0; i < DM_PAGE; i++) p[i] = (uint8_t) (i * 3 + (i >> 8));
			break;
		case 1:
			for (int i = 0; i < DM_PAGE; i++) {
				int row = i / stride, col = i % stride;
				p[i] = (uint8_t) (row * 7 + col / chan + (int) (rnd() & 1));
			}
			break;
		case 2:
			for (int i = 0; i < DM_PAGE; i++) {
				int f = i % 24;
				p[i] = f < 4   ? (uint8_t) ((i / 24) >> (8 * f))
					   : f < 8 ? (uint8_t) (rnd() & 3)
							   : 0x41;
			}
			break;
		case 3:
			for (int i = 0; i + 4 <= DM_PAGE; i += 4) {
				uint32_t v = 0x10000000u + (uint32_t) (i / 4) * 40u;
				memcpy(p + i, &v, 4);
			}
			break;
		case 4:
			for (int i = 0; i + 4 <= DM_PAGE; i += 4) {
				uint32_t v = (uint32_t) (i / 4) * (uint32_t) (i / 4) * 3u + (uint32_t) (rnd() & 7);
				memcpy(p + i, &v, 4);
			}
			break;
		case 5:
			for (int i = 0; i < DM_PAGE; i++) p[i] = (uint8_t) "the quick brown fox "[i % 20];
			break;
		case 6:
			for (int i = 0; i + 8 <= DM_PAGE; i += 8) {
				uint64_t v = 0x7fff00000000ull + (uint64_t) (i / 8) * 24u;
				memcpy(p + i, &v, 8);
			}
			break;
		default:
			for (int i = 0; i < DM_PAGE; i++) p[i] = (uint8_t) rnd();
	}
}

static void mk_sample(dm_sample* s) {
	memset(s, 0, sizeof *s);
	int stride = 100 + (int) (rnd() % 1200), chan = 1 + (int) (rnd() % 4);
	gen_page(s->cur, (int) rnd(), stride, chan);
	gen_page(s->left, (int) rnd(), stride, chan);
	s->has_parent = (rnd() & 1) != 0;
	if (s->has_parent) {
		if (rnd() & 1) {
			memcpy(s->parent, s->cur, DM_PAGE);
			for (int i = 0; i < 40; i++) s->parent[rnd() % DM_PAGE] ^= (uint8_t) rnd();
		}
		else {
			gen_page(s->parent, (int) rnd(), stride, chan);
		}
	}
	s->has_module = (rnd() & 1) != 0;
	if (s->has_module) {
		memcpy(s->module, s->cur, DM_PAGE);
		for (int i = 0; i < 60; i++) s->module[rnd() % DM_PAGE] ^= (uint8_t) rnd();
	}
	s->page = rnd() % 64;
	s->lag_c = (uint16_t) (1 + rnd() % 8);
	s->lag_s = (uint16_t) (1 + rnd() % (rnd() % 8 ? 2500 : 5000));
	s->family = rnd() % 50;
}

static dm_sample* alloc_samples(size_t n) {
	dm_sample* a = calloc(n, sizeof *a);
	if (!a) exit(2);
	return a;
}

// #region text form, canonical form, encoding

static void test_forms(void) {
	dm_dsl p;
	dm_error e;
	char buf[256];
	CHECK(dm_dsl_parse("w1 x4 x256 + x260 -", &p, &e) == DM_OK);
	CHECK(p.n == 5 && p.w == 1 && p.t[1].arg == 256);
	CHECK(dm_dsl_valid(&p));
	CHECK(dm_dsl_parse("w1 C S + S+C -", &p, &e) == DM_OK);
	CHECK(dm_dsl_print(&p, buf, sizeof buf) == DM_OK && strcmp(buf, "w1 C S + S+C -") == 0);
	CHECK(dm_dsl_parse("w4 x1 k2 * x2 -", &p, &e) == DM_OK);
	CHECK(dm_dsl_parse("w4 p p-1 - x1 +", &p, &e) == DM_OK);
	CHECK(dm_dsl_parse("w4 x1 x2 x3 med3", &p, &e) == DM_OK);
	CHECK(dm_dsl_parse("w2 p k0x10 sel", &p, &e) != DM_OK);
	CHECK(dm_dsl_parse("w3 x1", &p, &e) != DM_OK);
	CHECK(dm_dsl_parse("w1 x1 +", &p, &e) != DM_OK);
	CHECK(dm_dsl_parse("w1 x1 x2", &p, &e) != DM_OK);
	CHECK(dm_dsl_parse("w1 x0", &p, &e) != DM_OK);
	CHECK(dm_dsl_parse("w1 x9999", &p, &e) != DM_OK);
	CHECK(dm_dsl_parse("w1 foo", &p, &e) != DM_OK);
	CHECK(dm_dsl_parse("", &p, &e) != DM_OK);
	CHECK(
		dm_dsl_parse("w1 x1 x1 x1 x1 x1 x1 x1 x1 x1 x1 x1 x1 + + + + + + + + + + + +", &p, &e) !=
		DM_OK
	);
	CHECK(dm_dsl_parse("w1 k99999999999999999999999", &p, &e) != DM_OK);

	dm_dsl a, b;
	dm_dsl_parse("w4 x1 x2 +", &a, &e);
	dm_dsl_parse("w4 x2 x1 +", &b, &e);
	CHECK(dm_dsl_hash(&a) == dm_dsl_hash(&b));
	dm_dsl_parse("w4 x1 x2 -", &a, &e);
	dm_dsl_parse("w4 x2 x1 -", &b, &e);
	CHECK(dm_dsl_hash(&a) != dm_dsl_hash(&b));
	dm_dsl_parse("w1 k3 k5 + x1 +", &a, &e);
	dm_dsl_parse("w1 x1 k8 +", &b, &e);
	CHECK(dm_dsl_hash(&a) == dm_dsl_hash(&b));
	dm_dsl_canon(&a);
	CHECK(a.n == 3);
	dm_dsl_parse("w1 k1 x3 k9 sel", &a, &e);
	dm_dsl_canon(&a);
	CHECK(a.n == 1 && a.t[0].op == DSL_LAG);
	dm_dsl_parse("w1 k255 k2 +", &a, &e);
	dm_dsl_canon(&a);
	CHECK(a.n == 1 && a.t[0].arg == 1);
	dm_dsl_parse("w1 x1 x2 x3 med3", &a, &e);
	CHECK(dm_dsl_hash(&a) != 0);

	// every random program: canonical form is valid, idempotent, and print/parse/encode round trip
	dm_rng_seed(&rg, 11);
	for (int i = 0; i < 4000; i++) {
		dm_dsl q, r;
		int w = 1 << (rnd() % 4);
		dm_dsl_random(&rg, w, DM_DSL_MAXTOK, 64, &q);
		CHECK(dm_dsl_valid(&q));
		r = q;
		CHECK(dm_dsl_canon(&r) == DM_OK && dm_dsl_valid(&r) && r.n <= q.n);
		dm_dsl r2 = r;
		dm_dsl_canon(&r2);
		CHECK(r2.n == r.n && memcmp(r2.t, r.t, sizeof(dm_tok) * r.n) == 0);
		if (dm_dsl_print(&q, buf, sizeof buf) == DM_OK) {
			dm_dsl pp;
			CHECK(dm_dsl_parse(buf, &pp, &e) == DM_OK && dm_dsl_hash(&pp) == dm_dsl_hash(&q));
		}
		uint8_t enc[256];
		size_t st, th;
		int n = dm_dsl_encode(&q, enc, sizeof enc, &st, &th);
		CHECK(n > 0 && (size_t) n == st + th);
		dm_dsl dd;
		CHECK(dm_dsl_decode(enc, (size_t) n, &dd) == DM_OK && dd.n == q.n && dd.w == q.w);
		CHECK(dm_dsl_hash(&dd) == dm_dsl_hash(&q));
	}
	// canonical form keeps the prediction
	for (int i = 0; i < 300; i++) {
		dm_dsl q, r;
		dm_sample* s = alloc_samples(1);
		mk_sample(s);
		dm_dsl_random(&rg, 1 << (rnd() % 4), DM_DSL_MAXTOK, 64, &q);
		r = q;
		dm_dsl_canon(&r);
		dm_dsl_ctx c;
		dm_dsl_ctx_of(s, &c);
		for (int el = 0; el < (int) DM_PAGE / q.w; el += 37) {
			CHECK(
				dm_dsl_predict_elem(&q, &c, s->cur, el) == dm_dsl_predict_elem(&r, &c, s->cur, el)
			);
		}
		free(s);
	}
	// malformed encodings never crash
	for (int i = 0; i < 20000; i++) {
		uint8_t junk[40];
		size_t n = rnd() % sizeof junk;
		for (size_t j = 0; j < n; j++) junk[j] = (uint8_t) rnd();
		dm_dsl dd;
		int r = dm_dsl_decode(junk, n, &dd);
		CHECK(r == DM_OK ? dm_dsl_valid(&dd) : 1);
	}
	uint8_t big[16] = {0x02, DSL_CONST, 0xff, 0xff, 0xff, 0xff, 0xff,
					   0xff, 0xff,      0xff, 0xff, 0xff, 0xff};
	dm_dsl dd;
	CHECK(dm_dsl_decode(big, sizeof big, &dd) != DM_OK);
}

// #endregion

// #region semantics

static void test_semantics(void) {
	CHECK(dm_dsl_apply(DSL_ADD, 200, 100, 0, 1) == 44);
	CHECK(dm_dsl_apply(DSL_SUB, 1, 2, 0, 2) == 0xffff);
	CHECK(dm_dsl_apply(DSL_SHL, 1, 9, 0, 1) == 2);
	CHECK(dm_dsl_apply(DSL_SHR, 0x80, 9, 0, 1) == 0x40);
	CHECK(dm_dsl_apply(DSL_MUL, 0xffffffffull, 0xffffffffull, 0, 4) == 1);
	CHECK(dm_dsl_apply(DSL_AVG, 255, 254, 0, 1) == 254);
	CHECK(dm_dsl_apply(DSL_AVG, ~0ull, ~0ull - 1, 0, 8) == ~0ull - 1);
	CHECK(dm_dsl_apply(DSL_MED3, 9, 1, 5, 1) == 5);
	CHECK(dm_dsl_apply(DSL_MED3, 1, 1, 200, 1) == 1);
	CHECK(dm_dsl_apply(DSL_SEL, 0, 7, 9, 1) == 9);
	CHECK(dm_dsl_apply(DSL_SEL, 3, 7, 9, 1) == 7);

	// causal reads: a lag shorter than the element reads only the earlier bytes
	dm_sample* s = alloc_samples(1);
	for (int i = 0; i < DM_PAGE; i++) {
		s->cur[i] = (uint8_t) (i + 1);
		s->left[i] = (uint8_t) (200 + i);
	}
	s->page = 1;
	s->lag_c = 2;
	s->lag_s = 3;
	dm_dsl p;
	dm_error e;
	dm_dsl_ctx c;
	dm_dsl_ctx_of(s, &c);
	dm_dsl_parse("w4 C", &p, &e);
	// element 1: bytes 4..7 minus lag 2 = bytes 2..5, but bytes >= 4 are not decoded yet
	CHECK(dm_dsl_predict_elem(&p, &c, s->cur, 1) == (3u | 4u << 8));
	dm_dsl_parse("w1 S", &p, &e);
	CHECK(dm_dsl_predict_elem(&p, &c, s->cur, 0) == s->left[DM_PAGE - 3]);
	dm_dsl_parse("w1 x1", &p, &e);
	CHECK(dm_dsl_predict_elem(&p, &c, s->cur, 0) == s->left[DM_PAGE - 1]);
	s->page = 8;
	dm_dsl_ctx_of(s, &c);
	CHECK(dm_dsl_predict_elem(&p, &c, s->cur, 0) == 0);
	dm_dsl_parse("w1 p", &p, &e);
	CHECK(dm_dsl_predict_elem(&p, &c, s->cur, 5) == 0);
	s->has_parent = 1;
	memset(s->parent, 9, DM_PAGE);
	dm_dsl_ctx_of(s, &c);
	CHECK(dm_dsl_predict_elem(&p, &c, s->cur, 5) == 9);
	dm_dsl_parse("w4 p+1", &p, &e);
	CHECK(dm_dsl_predict_elem(&p, &c, s->cur, 1023) == 0);
	CHECK(dm_dsl_predict_elem(&p, &c, s->cur, 3) == 0x09090909u);
	dm_dsl_parse("w4 p-1", &p, &e);
	CHECK(dm_dsl_predict_elem(&p, &c, s->cur, 0) == 0);
	dm_dsl_parse("w1 m", &p, &e);
	CHECK(dm_dsl_uses_mod(&p));
	// no module image reads zero; with one the leaf is the module byte at the same offset
	CHECK(dm_dsl_predict_elem(&p, &c, s->cur, 5) == 0);
	s->has_module = 1;
	memset(s->module, 0, DM_PAGE);
	s->module[5] = 77;
	dm_dsl_ctx_of(s, &c);
	CHECK(dm_dsl_predict_elem(&p, &c, s->cur, 5) == 77);
	dm_dsl_parse("w4 m", &p, &e);
	CHECK(dm_dsl_predict_elem(&p, &c, s->cur, 1) == 77u << 8);
	for (int path = DM_PATH_SCALAR; path <= DM_PATH_AVX512; path++) {
		if (!dm_screen_path_ok(path)) continue;
		uint32_t b = 0;
		CHECK(dm_screen_cpu(path, 1, &p, 1, s, 1, &b) == DM_OK);
		CHECK(b == dm_dsl_ref_bits(&p, s));
		s->has_module = 0;
		uint32_t b0 = 0;
		dm_screen_cpu(path, 1, &p, 1, s, 1, &b0);
		CHECK(b0 == dm_dsl_ref_bits(&p, s));
		s->has_module = 1;
	}
	free(s);

	// rice bits: a constant residual stream of zero costs one bit per element at k = 0
	uint64_t zz[DM_PAGE] = {0};
	int k;
	CHECK(dm_dsl_rice_bits(zz, 4096, 1, &k) == 4096 && k == 0);
	CHECK(dm_dsl_rice_bits(zz, 1024, 4, &k) == 1024);
	for (int i = 0; i < 1024; i++) zz[i] = 0xfffffff0u;
	CHECK(dm_dsl_rice_bits(zz, 1024, 4, &k) == 1024u * 33);
	CHECK(
		dm_dsl_bytes(0) == 2 && dm_dsl_bytes(1) == 3 && dm_dsl_bytes(8) == 3 && dm_dsl_bytes(9) == 4
	);
}

// #endregion

// #region encode and decode of pages

static void test_pages(void) {
	dm_rng_seed(&rg, 21);
	dm_sample* s = alloc_samples(1);
	int ok = 0, total = 0, nmod = 0;
	for (int i = 0; i < 400; i++) {
		mk_sample(s);
		dm_dsl p;
		int w = 1 << (rnd() % 4);
		dm_dsl_random(&rg, w, DM_DSL_MAXTOK, 64, &p);
		nmod += dm_dsl_uses_mod(&p);
		dm_dsl_ctx c;
		dm_dsl_ctx_of(s, &c);
		dm_buf out = {0};
		CHECK(dm_dsl_encode_page(&p, &c, s->cur, 7, &out) == DM_OK);
		uint32_t bits = dm_dsl_ref_bits(&p, s);
		CHECK(out.n == (size_t) dm_dsl_bytes(bits));
		uint8_t page[DM_PAGE];
		int r = dm_dsl_decode_page(&p, &c, out.p, out.n, page);
		CHECK(r == DM_OK && memcmp(page, s->cur, DM_PAGE) == 0);
		total++;
		ok += r == DM_OK && memcmp(page, s->cur, DM_PAGE) == 0;
		// truncation and trailing bytes are refused
		CHECK(dm_dsl_decode_page(&p, &c, out.p, out.n - 1, page) != DM_OK || out.n <= 3);
		dm_buf_put(&out, "\0", 1);
		CHECK(dm_dsl_decode_page(&p, &c, out.p, out.n, page) != DM_OK);
		out.n = 0;
		dm_buf_free(&out);
	}
	CHECK(total > 300 && ok == total && nmod > 20);
	// garbage never crashes the decoder
	dm_dsl p;
	dm_error e;
	dm_dsl_parse("w4 x1 p +", &p, &e);
	dm_dsl_ctx c = {0};
	for (int i = 0; i < 2000; i++) {
		uint8_t junk[600], page[DM_PAGE];
		size_t n = rnd() % sizeof junk;
		for (size_t j = 0; j < n; j++) junk[j] = (uint8_t) rnd();
		if (n > 1) junk[1] = (uint8_t) (rnd() % 40);
		dm_dsl_decode_page(&p, &c, junk, n, page);
	}
	free(s);
}

// #endregion

// #region parity with the price stage

typedef struct {
	const char* text;
	int pred;
} base_t;

static void test_codec_parity(void) {
	static const base_t B[] = {
		{"w1 x1", DM_P_STRIDE1}, {"w1 C", DM_P_STRIDEC},
		{"w1 S", DM_P_UP},       {"w1 C S + C S S+C med3 -", DM_P_MED},
		{"w1 p", DM_P_TDELTA},   {"w4 x1", DM_P_W32},
	};
	dm_rng_seed(&rg, 31);
	dm_sample* s = alloc_samples(1);
	dm_dsl prog[6];
	dm_error e;
	for (int b = 0; b < 6; b++) CHECK(dm_dsl_parse(B[b].text, &prog[b], &e) == DM_OK);
	int compared[6] = {0};
	for (int i = 0; i < 1000; i++) {
		mk_sample(s);
		dm_codec_ctx cc;
		memset(&cc, 0, sizeof cc);
		cc.left = s->left;
		cc.parent = s->has_parent ? s->parent : NULL;
		cc.lag_c = s->lag_c;
		cc.lag_s = s->lag_s;
		cc.page = s->page;
		for (int b = 0; b < 6; b++) {
			if (B[b].pred == DM_P_TDELTA && !s->has_parent) continue;
			int want = dm_codec_cost(B[b].pred, s->cur, &cc);
			int got = dm_dsl_bytes(dm_dsl_ref_bits(&prog[b], s));
			CHECK(want == got);
			if (want != got) {
				fprintf(
					stderr, "  pred %d page %u C %u S %u: codec %d dsl %d\n", B[b].pred, s->page,
					s->lag_c, s->lag_s, want, got
				);
			}
			compared[b]++;
		}
	}
	for (int b = 0; b < 6; b++) CHECK(compared[b] >= 400);
	free(s);
}

// #endregion

// #region paths agree

static int run_paths(int nprog, int nsamp, int nthreads) {
	dm_rng_seed(&rg, 41);
	dm_sample* s = alloc_samples((size_t) nsamp);
	for (int i = 0; i < nsamp; i++) mk_sample(&s[i]);
	dm_dsl* progs = calloc((size_t) nprog, sizeof *progs);
	for (int i = 0; i < nprog; i++) {
		int w = 1 << (rnd() % 4);
		dm_dsl_random(&rg, w, DM_DSL_MAXTOK, i % 3 ? 64 : 8, &progs[i]);
	}
	size_t cells = (size_t) nprog * (size_t) nsamp;
	uint32_t *ref = malloc(cells * 4), *got = malloc(cells * 4);
	int rc = dm_screen_cpu(DM_PATH_SCALAR, nthreads, progs, (size_t) nprog, s, (size_t) nsamp, ref);
	CHECK(rc == DM_OK);
	int paths[2] = {DM_PATH_AVX2, DM_PATH_AVX512};
	int bad_paths = 0;
	for (int k = 0; k < 2; k++) {
		if (!dm_screen_path_ok(paths[k])) {
			printf("  path %d not supported here, skipped\n", paths[k]);
			continue;
		}
		clock_t t0 = clock();
		rc = dm_screen_cpu(paths[k], nthreads, progs, (size_t) nprog, s, (size_t) nsamp, got);
		CHECK(rc == DM_OK);
		size_t diff = 0;
		for (size_t i = 0; i < cells; i++) diff += ref[i] != got[i];
		CHECK(diff == 0);
		if (diff) bad_paths++;
		printf(
			"  path %s: %zu cells, %zu differ (%.2f cpu s)\n", k ? "avx512" : "avx2", cells, diff,
			(double) (clock() - t0) / CLOCKS_PER_SEC
		);
	}
	// the slow definition agrees with the staged scalar path on a subset
	size_t nref = 0, dref = 0;
	for (int i = 0; i < nprog; i += nprog > 500 ? nprog / 250 : 1) {
		for (int j = 0; j < nsamp; j += nsamp > 8 ? nsamp / 4 : 1) {
			nref++;
			dref +=
				dm_dsl_ref_bits(&progs[i], &s[j]) != ref[(size_t) i * (size_t) nsamp + (size_t) j];
		}
	}
	CHECK(nref > 0 && dref == 0);
	free(s);
	free(progs);
	free(ref);
	free(got);
	return bad_paths;
}

// #endregion

int main(int argc, char** argv) {
	int slow = argc > 1 && strcmp(argv[1], "slow") == 0;
	test_forms();
	test_semantics();
	test_pages();
	test_codec_parity();
	if (slow)
		run_paths(10000, 64, 4);
	else
		run_paths(300, 12, 2);
	printf("test_dsl%s: %d checks, %d failed\n", slow ? " (slow)" : "", t_n, t_f);
	return t_f ? 1 : 0;
}
