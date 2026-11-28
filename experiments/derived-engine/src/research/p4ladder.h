#ifndef DM_P4LADDER_H
#define DM_P4LADDER_H

#include "engine.h"

// one rung: coded is what the decoder reads, metadata the layout it needs beside it
typedef struct dm_p4_rung {
	int present;       // 0 when the rung does not apply (no parent, no recognized blocks)
	uint64_t coded;
	uint64_t metadata;
	double enc_s, dec_s;
	int verified;      // 1 when the decode reproduced the regime's bytes
} dm_p4_rung;

typedef struct dm_p4_image {
	uint64_t raw;
	uint64_t zero_pages;
	uint64_t dead_bytes;
	size_t dead_ranges, live_blocks;
	dm_p4_rung b0, b1, b2_l3, b2_l19, b3_page, b3_l3, b3_l19, b4_l19, b5;
	int cdc_present;
	size_t cdc_chunks;
	double cdc_share_w64k; // parent chunk within 64 KiB of the same offset, share of child bytes
	double cdc_share_any;  // identical parent chunk anywhere in the parent
	uint64_t b5_hits, b5_misses, b5_hit_bytes;
} dm_p4_image;

// measures every rung for one image; par and par_map are NULL for a chain's first image
int dm_p4_measure(const uint8_t *cur, size_t n, const dm_alloc_map *cur_map, const uint8_t *par,
	size_t np, const dm_alloc_map *par_map, dm_p4_image *out, dm_error *err);

// derived p4 ladder <chain-dir>... --module <wasm> --out <json>
int dm_p4_main(int argc, char **argv);

#endif
