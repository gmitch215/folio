// gen: determinism, section layout, size range and ground truth. Run from engine/.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/pipeline/gen.h"

static int checks;

static void check(int ok, const char* what) {
	checks++;
	if (!ok) {
		fprintf(stderr, "FAIL: %s\n", what);
		exit(1);
	}
}

static size_t uleb_at(const uint8_t* p, size_t n, size_t* pos) {
	size_t v = 0;
	for (unsigned sh = 0;; sh += 7) {
		check(*pos < n && sh < 35, "uleb in bounds");
		uint8_t b = p[(*pos)++];
		v |= (size_t) (b & 0x7f) << sh;
		if (!(b & 0x80)) return v;
	}
}

// walks the sections; every section must fit exactly and the ids must be in spec order
static void check_layout(const dm_buf* w, uint32_t* datacount, uint32_t* ndata) {
	const uint8_t* p = w->p;
	size_t n = w->n, pos = 8;
	check(n > 8 && !memcmp(p, "\0asm\x01\0\0\0", 8), "magic and version");
	int last = 0;
	const int order[] = {1, 3, 5, 7, 12, 10, 11};
	while (pos < n) {
		uint8_t id = p[pos++];
		size_t sz = uleb_at(p, n, &pos);
		check(sz <= n - pos, "section fits the module");
		int rank = -1;
		for (size_t i = 0; i < sizeof order / sizeof *order; i++)
			if (order[i] == id) rank = (int) i;
		check(rank >= 0 && rank >= last, "section ids in spec order");
		last = rank;
		if (id == 12) {
			size_t q = pos;
			*datacount = (uint32_t) uleb_at(p, n, &q);
		}
		if (id == 11) {
			size_t q = pos;
			*ndata = (uint32_t) uleb_at(p, n, &q);
		}
		pos += sz;
	}
	check(pos == n, "sections end at the file end");
}

static void test_determinism(void) {
	for (uint64_t seed = 1; seed <= 12; seed++) {
		dm_buf a = {0}, b = {0};
		dm_gen_truth ta, tb;
		dm_error err = {0};
		check(dm_gen_module(seed, &a, &ta, &err) == DM_OK, "generate");
		check(dm_gen_module(seed, &b, &tb, &err) == DM_OK, "generate again");
		check(a.n == b.n && !memcmp(a.p, b.p, a.n), "same seed, same bytes");
		check(ta.nregions == tb.nregions, "same seed, same truth");
		dm_buf_free(&a);
		dm_buf_free(&b);
	}
	dm_buf a = {0}, b = {0};
	dm_gen_truth t;
	dm_error err = {0};
	dm_gen_module(1, &a, &t, &err);
	dm_gen_module(2, &b, &t, &err);
	check(!(a.n == b.n && !memcmp(a.p, b.p, a.n)), "different seeds differ");
	dm_buf_free(&a);
	dm_buf_free(&b);
}

static void test_shape(void) {
	size_t lo = (size_t) -1, hi = 0;
	for (uint64_t seed = 1; seed <= 60; seed++) {
		dm_buf w = {0};
		dm_gen_truth t;
		dm_error err = {0};
		check(dm_gen_module(seed, &w, &t, &err) == DM_OK, "generate for shape");
		uint32_t dc = 0, nd = 0;
		check_layout(&w, &dc, &nd);
		check(dc == nd && nd >= 2, "data count matches passive segments");
		check(t.mem_pages >= 16 && t.mem_pages <= 1024, "memory 1 to 64 MiB");
		check(t.phases >= 3 && t.phases <= 5, "three to five phases");
		if (w.n < lo) lo = w.n;
		if (w.n > hi) hi = w.n;
		check(w.n >= 10 * 1024 && w.n <= 200 * 1024, "module 10 to 200 KiB");
		for (size_t i = 0; i < t.nregions; i++) {
			const dm_gen_region* r = &t.regions[i];
			check(
				(uint64_t) r->base + r->len <= (uint64_t) t.mem_pages * 65536,
				"planted range stays in memory"
			);
		}
		dm_buf_free(&w);
	}
	printf("module size range over 60 seeds: %zu to %zu bytes\n", lo, hi);
}

static void test_truth(void) {
	for (uint64_t seed = 5; seed <= 9; seed++) {
		dm_buf w = {0}, tsv = {0};
		dm_gen_truth t;
		dm_error err = {0};
		check(dm_gen_module(seed, &w, &t, &err) == DM_OK, "generate for truth");
		check(dm_gen_truth_tsv(seed, &t, &tsv) == DM_OK, "truth tsv");
		char* text = malloc(tsv.n + 1);
		memcpy(text, tsv.p, tsv.n);
		text[tsv.n] = '\0';
		size_t lines = 0;
		for (char* s = text; *s; s++)
			if (*s == '\n') lines++;
		check(lines == t.nregions + 1, "one row per region and a header");
		for (size_t i = 0; i < t.nregions; i++) {
			char key[64];
			snprintf(
				key, sizeof key, "\t%u\t%s\t%u\t%u\t", t.regions[i].phase, t.regions[i].kind,
				t.regions[i].base, t.regions[i].len
			);
			check(strstr(text, key) != NULL, "every planted range is named");
		}
		free(text);
		dm_buf_free(&w);
		dm_buf_free(&tsv);
	}
}

// DM_GEN_DUMP=<dir> writes gen-<seed>.wasm and truth-<seed>.tsv for seeds 1..8 (validity runs)
static void dump_seeds(const char* dir) {
	for (uint64_t seed = 1; seed <= 8; seed++) {
		dm_buf w = {0}, tsv = {0};
		dm_gen_truth t;
		dm_error err = {0};
		check(dm_gen_module(seed, &w, &t, &err) == DM_OK, "generate for dump");
		check(dm_gen_truth_tsv(seed, &t, &tsv) == DM_OK, "truth for dump");
		char path[512];
		snprintf(path, sizeof path, "%s/gen-%llu.wasm", dir, (unsigned long long) seed);
		FILE* f = fopen(path, "wb");
		check(f && fwrite(w.p, 1, w.n, f) == w.n, "write wasm");
		fclose(f);
		snprintf(path, sizeof path, "%s/truth-%llu.tsv", dir, (unsigned long long) seed);
		f = fopen(path, "wb");
		check(f && fwrite(tsv.p, 1, tsv.n, f) == tsv.n, "write truth");
		fclose(f);
		dm_buf_free(&w);
		dm_buf_free(&tsv);
	}
}

int main(void) {
	test_determinism();
	test_shape();
	test_truth();
	if (getenv("DM_GEN_DUMP")) dump_seeds(getenv("DM_GEN_DUMP"));
	printf("test_gen: %d checks passed\n", checks);
	return 0;
}
