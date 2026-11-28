#ifndef DM_M13_H
#define DM_M13_H

#include "engine.h"

// #region direct-access predictors

// a byte of the page comes from its offset and a few parameters, plus exact exceptions in the
// exact-tier payload (sorted u16 offsets or a bitmap with superblock counts), so one byte reads
// without decoding the page. These are measured beside the base predictors, not inside DM_P_*
enum { DM_DA_AFFINE, DM_DA_QUAD, DM_DA_PERIOD, DM_DA_XORI, DM_DA_N };

#define DM_DA_TAG 0xD0u // first encoded byte is DM_DA_TAG | kind
#define DM_DA_MAX_PERIOD 64

typedef struct dm_da_plan {
	int kind;
	int w;          // word bytes (1, 2, 4, 8), or the period in bytes for DM_DA_PERIOD
	uint64_t p[3];  // affine a, b; quad a, b, c (Newton form); xori c
	uint8_t table[DM_DA_MAX_PERIOD];
	int k;          // exceptions
	int cost;       // bytes including header, params and padded payload; DM_PAGE + 4 when unusable
} dm_da_plan;

// best plan of one kind over its widths or periods; live may be NULL (every byte live)
int dm_da_plan_page(int kind, const uint8_t *page, const uint8_t *live, dm_da_plan *pl);
int dm_da_encode(const dm_da_plan *pl, const uint8_t *page, const uint8_t *live, dm_buf *out);
int dm_da_decode(const uint8_t *enc, size_t n, const uint8_t *live, uint8_t *page);
// one byte without decoding the page; dead bytes read 0, as in a full decode
int dm_da_get(const uint8_t *enc, size_t n, const uint8_t *live, uint32_t off, uint8_t *v);

// one byte of an exact-tier encoding (zero, const, module, temporal, match, lut) from dm_codec_encode
int dm_exact_get(int pred, const uint8_t *enc, size_t n, const dm_codec_ctx *c, uint32_t off,
	uint8_t *v);

const char *dm_da_name(int kind);
int dm_codec_internal_exc_tier(int k); // codec.c

// #endregion

// #region sidecar rows

// keep/m13/<rows dir>/<snapshot>.bin: "DMM13R01", then u32 version, record size, count, and the
// count of the base rows file it was built from; one record per base row, in the same order
#define DM_M13_VERSION 1u

typedef struct dm_m13_rec {
	uint32_t page;
	uint16_t cost[DM_DA_N];
	uint8_t w[DM_DA_N];   // width or period of each plan
} dm_m13_rec;

_Static_assert(sizeof(dm_m13_rec) == 16, "dm_m13_rec must stay 16 bytes");

// plans every page named by the base rows (rows_n records) and writes recs; pages whose base
// best is zero or const, or dead, get unusable costs without planning. verify_every N > 0 round
// trips 1 in N planned pages (decode and 16 random gets) and every page a plan wins
typedef struct dm_m13_stats {
	uint64_t pages, planned, wins, verified, verify_failures;
	uint64_t best[DM_DA_N];
} dm_m13_stats;

int dm_m13_snapshot(const dm_mem *cur, const dm_alloc_map *live, const dm_row *rows, size_t rows_n,
	int verify_every, dm_m13_rec *recs, dm_m13_stats *st, dm_error *err);

// #endregion

// #region access profile

#define DM_M13_PROFILE_VERSION 1u

// joins the instrumented run's counter memory (instr.h layout) with memory 0 of the same coredump,
// priced standalone (module image as the only reference) with direct-access plans, and appends one
// JSON object to out: working set, hot-set sizes, access share by representation class, read
// amplification weighted by reads, retained bytes under hot-set policies, site concentration
typedef struct dm_m13_profile_in {
	uint64_t bin_id;
	uint32_t family;
	const char *wfamily;    // optional: an adapter workload's family name, which is not the binary family
	const char *input;
	uint64_t fuel;          // budget of the coredump's run
	const dm_mem *mem0, *counters, *module_img;
	const dm_alloc_map *live;
	uint32_t nsites, skipped_sites;
	// optional: the simulator's class table (m13sim.h), 8 bytes a page from the standalone oracle's
	// pick: u32 bytes, u8 direct (implicit, self or ref forms), u8 predictor, u16 0
	dm_buf *classes;
} dm_m13_profile_in;

int dm_m13_profile(const dm_m13_profile_in *in, dm_buf *out, dm_error *err);

// #endregion

// #region report

// reads keep/rows, keep/init-rows and keep/rows-validation with their sidecars under keep/m13,
// keep/snap_stats.jsonl for q and parents, and writes the M13 report to out_json
int dm_m13_analysis_run(const char *keep_dir, const char *out_json, dm_error *err);

// #endregion

#endif
