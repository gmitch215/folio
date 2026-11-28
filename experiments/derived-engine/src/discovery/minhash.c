#include <stddef.h>
#include <stdint.h>

#include "engine.h"

// #region minhash

static uint64_t mix64(uint64_t z) {
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
	return z ^ (z >> 31);
}

// not in engine.h yet; wasm.c calls it with the distinct shape hashes of a module
void dm_minhash_sketch(const uint64_t* hs, size_t n, uint32_t out[64]) {
	for (int i = 0; i < 64; i++) {
		uint64_t seed = mix64(0x9e3779b97f4a7c15ULL * (uint64_t) (i + 1));
		uint64_t best = UINT64_MAX;
		for (size_t j = 0; j < n; j++) {
			uint64_t h = mix64(hs[j] ^ seed);
			if (h < best) best = h;
		}
		out[i] = n ? (uint32_t) best : 0xffffffffu;
	}
}

static int is_empty(const uint32_t* a) {
	for (int i = 0; i < 64; i++)
		if (a[i] != 0xffffffffu) return 0;
	return 1;
}

double dm_minhash_jaccard(const uint32_t* a, const uint32_t* b) {
	if (is_empty(a) || is_empty(b)) return 0.0;
	int eq = 0;
	for (int i = 0; i < 64; i++) eq += a[i] == b[i];
	return eq / 64.0;
}

// #endregion
