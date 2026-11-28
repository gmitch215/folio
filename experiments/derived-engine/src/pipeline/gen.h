#ifndef DM_GEN_H
#define DM_GEN_H

#include <stddef.h>
#include <stdint.h>

#include "engine.h"

#define DM_GEN_MAX_REGIONS 96
#define DM_GEN_PARAMS 160

// one planted structure, or one mutation pass (kind "mutate", base 0, len = memory)
typedef struct dm_gen_region {
	uint32_t phase;
	char kind[16];
	uint32_t base;
	uint32_t len;
	char params[DM_GEN_PARAMS];
} dm_gen_region;

typedef struct dm_gen_truth {
	uint32_t mem_pages;   // 64 KiB pages of linear memory, 16..1024
	uint32_t phases;      // 3..5
	size_t nregions;
	dm_gen_region regions[DM_GEN_MAX_REGIONS];
} dm_gen_truth;

// builds a WASI-free command module (exports _start and memory) from seed; deterministic
int dm_gen_module(uint64_t seed, dm_buf *wasm, dm_gen_truth *truth, dm_error *err);

// header line then one row per region: seed, phase, kind, base, len, params
int dm_gen_truth_tsv(uint64_t seed, const dm_gen_truth *truth, dm_buf *out);

#endif
