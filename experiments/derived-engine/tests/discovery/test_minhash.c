#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// the tinyimg check needs the distinct shape hashes, which live in dm_static
#include "../../src/pipeline/wasm.c"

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

static uint64_t rng = 0x9e3779b97f4a7c15ULL;

static uint64_t next_rand(void) {
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return rng;
}

static void sketch_of(const uint64_t* hs, size_t n, uint32_t out[64]) {
	dm_minhash_sketch(hs, n, out);
}

static void* read_file_for_test(const char* path, size_t* n) {
	FILE* f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	long len = ftell(f);
	fseek(f, 0, SEEK_SET);
	void* b = malloc((size_t) len);
	if (!b || fread(b, 1, (size_t) len, f) != (size_t) len) {
		fclose(f);
		free(b);
		return NULL;
	}
	fclose(f);
	*n = (size_t) len;
	return b;
}

int main(void) {
	enum
	{
		N = 1000
	};
	static uint64_t a[N], b[N], c[N];
	static uint32_t sa[64], sb[64], sc[64];
	for (int i = 0; i < N; i++) a[i] = next_rand();

	sketch_of(a, N, sa);
	CHECK(dm_minhash_jaccard(sa, sa) == 1.0, "identical sets give 1.0");

	// b is a with every tenth element removed: the true Jaccard is 0.9
	size_t nb = 0;
	for (int i = 0; i < N; i++)
		if (i % 10) b[nb++] = a[i];
	sketch_of(b, nb, sb);
	double est = dm_minhash_jaccard(sa, sb);
	CHECK(
		est > 0.9 - 0.08 && est < 0.9 + 0.08, "10%% removed estimate %.3f within 0.08 of 0.9", est
	);

	printf("minhash: synthetic 10%% removed estimate %.3f (true 0.900)\n", est);

	for (int i = 0; i < N; i++) c[i] = next_rand();
	sketch_of(c, N, sc);
	est = dm_minhash_jaccard(sa, sc);
	CHECK(est < 0.05, "disjoint sets near 0 (%.3f)", est);

	uint32_t se[64];
	sketch_of(NULL, 0, se);
	int all_max = 1;
	for (int i = 0; i < 64; i++) all_max &= se[i] == 0xffffffffu;
	CHECK(all_max, "empty set sketch is all 0xffffffff");
	CHECK(dm_minhash_jaccard(se, se) == 0.0, "empty set has Jaccard 0 with itself");
	CHECK(dm_minhash_jaccard(se, sa) == 0.0, "empty set has Jaccard 0 with a set");

	// tinyimg against itself with about 10% of its distinct shape hashes removed
	char path[512];
	snprintf(path, sizeof path, "%s/tinyimg.wasm", DM_FIXTURE_DIR);
	size_t len;
	uint8_t* buf = (uint8_t*) read_file_for_test(path, &len);
	CHECK(buf != NULL, "read tinyimg");
	if (buf) {
		dm_static* s = NULL;
		int rc = dm_static_analyze(buf, len, &s, NULL);
		CHECK(rc == 0 && s, "tinyimg analyzes");
		if (s && rc == 0) {
			uint32_t n = s->shape_distinct;
			uint64_t* keep = malloc((size_t) n * sizeof *keep);
			size_t kept = 0;
			for (uint32_t i = 0; i < n; i++)
				if (i % 10) keep[kept++] = s->shape_h[i];
			uint32_t full[64], part[64];
			sketch_of(s->shape_h, n, full);
			sketch_of(keep, kept, part);
			double truth = (double) kept / (double) n;
			double e = dm_minhash_jaccard(full, part);
			CHECK(
				e > truth - 0.08 && e < truth + 0.08,
				"tinyimg 10%% removed: estimate %.3f, true %.3f", e, truth
			);
			CHECK(dm_minhash_jaccard(full, full) == 1.0, "tinyimg identical sets give 1.0");
			free(keep);
		}
		dm_static_free(s);
		free(buf);
	}
	printf("test_minhash: %d passed, %d failed\n", n_pass, n_fail);
	return n_fail ? 1 : 0;
}
