#ifndef DM_POOLS_H
#define DM_POOLS_H

#include "dsl.h"
#include "m13.h"

// discovery pools for access cost and mutation cost

#define DM_POOL_R 64             // elements per restart block
#define DM_POOL_PER_PRED_B 700   // marginal compiled decoder bytes per predictor
#define DM_POOL_RESTART_B 1015   // restart layer, charged once
#define DM_POOL_MIN_WON 30
#define DM_POOL_MIN_FAMILIES 3
#define DM_POOL_ACCESS_MIN_PROMO 5 // promotion families an access pool needs before it can promote
#define DM_POOL_NS_NATIVE 1.5
#define DM_POOL_NS_SAVING 0.05
#define DM_POOL_BIG 0x7fffffff

enum { DM_POOL_ACCESS, DM_POOL_MUTATION };

// #region restart layout

// blocks of R elements of the program's width; predictor taps before a block start read 0, nothing
// is read from the left page, par and mod read at the absolute offset, one Rice parameter per page.
// Bytes: 2 header, 2 per block after the first (bit offset), then the bit stream. The block start
// offsets must fit 16 bits; a page that does not fit is not codable (bytes DM_POOL_BIG)
int dm_pool_restart_bytes(const dm_dsl *p, const dm_dsl_ctx *c, const uint8_t *cur, int R);
int dm_pool_restart_encode(const dm_dsl *p, const dm_dsl_ctx *c, const uint8_t *cur, int R,
	dm_buf *out);
int dm_pool_restart_decode(const dm_dsl *p, const dm_dsl_ctx *c, const uint8_t *enc, size_t n, int R,
	uint8_t *page);
// element e alone, decoding only its block up to e
int dm_pool_restart_get(const dm_dsl *p, const dm_dsl_ctx *c, const uint8_t *enc, size_t n, int R,
	int e, uint64_t *v);
// bits of block b under Rice parameter k (what a write to the block re-encodes)
int dm_pool_restart_block_bits(const dm_dsl *p, const dm_dsl_ctx *c, const uint8_t *cur, int R, int b,
	int k, uint32_t *bits);
// full encode, full decode, byte compare and 16 single-element reads; 1 when all agree
int dm_pool_roundtrip(const dm_dsl *p, const dm_dsl_ctx *c, const uint8_t *cur, int R, uint64_t seed);

// #endregion

// #region draw and statistics

// equal quota per family; a family with fewer samples gives all of them and the rest share what is
// left. The quotas sum to min(total, sum of counts)
void dm_pool_waterfill(const uint32_t *count, size_t nfam, uint32_t total, uint32_t *quota);
// weighted draw of k of n without replacement (Efraimidis and Spirakis keys, seeded); weights <= 0
// are never drawn; out holds the chosen indices in draw order, the count is returned
size_t dm_pool_draw(const float *w, size_t n, size_t k, uint64_t seed, uint32_t *out);
double dm_pool_spearman(const double *a, const double *b, size_t n);

// #endregion

// #region rules

typedef struct dm_pool_page {
	uint32_t family;
	int B;            // incumbent bytes
	int bytes_R;      // restart bytes, DM_POOL_BIG when not codable
	float weight;
	double t_inc;     // incumbent read ns (access) or update ns (mutation)
	double t_new;     // access: block decode ns; mutation: touched blocks x block encode ns
	uint8_t trip_ok;  // round trip held (judged for won pages)
} dm_pool_page;

typedef struct dm_pool_rules {
	int kind;
	size_t program_bytes;       // |P| + |theta|
	uint32_t n_promo_families;  // families of the whole promotion split of the pool
	int min_promo_families;     // below it the program is not evaluable
} dm_pool_rules;

typedef struct dm_pool_verdict {
	int evaluable, promotable;
	int failed_clause;          // first failed clause (1 net bytes, 2 ns, 3 pages and families, 5 round trip), 0 none
	unsigned failed_mask;       // bit n set when clause n failed
	char reason[64];
	int64_t net_bytes, incumbent_bytes;
	double ns_inc, ns_new;      // read-weighted means over the pool
	double ns_saving;           // 1 - ns_new / ns_inc
	uint32_t won, won_families, trip_fail, slower_pairs;
} dm_pool_verdict;

// the promotion clauses (1, 2, 3 and 5) on the promotion pool's judged pages
int dm_pool_judge(const dm_pool_page *pg, size_t n, const dm_pool_rules *r, dm_pool_verdict *v);

typedef struct dm_pool_release {
	uint32_t families, evaluated, holding; // release families, with enough pages, holding
	int evaluable;                          // at least 2 release families
	int holds;                              // every evaluated family holds
} dm_pool_release;

// clause 4: per release family, net bytes (after the program's own bytes) and the ns saving above zero
int dm_pool_judge_release(const dm_pool_page *pg, size_t n, const dm_pool_rules *r,
	dm_pool_release *out);

// #endregion

// #region measurements on the CPU

// fills pg for the access pool: restart bytes, incumbent and program read ns, round trips of won pages
// t_zstd is the measured full-page zstd-1 decode ns of the batch; t_prog the block decode ns of p
typedef struct dm_pool_meas {
	double t_zstd, t_prog, t_blockenc;
	uint32_t timed;
} dm_pool_meas;

void dm_pool_zstd_ns(const dm_sample *s, size_t n, double *t_zstd);
int dm_pool_eval_access(const dm_dsl *p, const dm_sample *s, const float *wt, size_t n, int R,
	double t_zstd, dm_pool_page *pg, dm_pool_meas *m);
int dm_pool_eval_mutation(const dm_dsl *p, const dm_sample *s, const float *wt, size_t n, int R,
	dm_pool_page *pg, dm_pool_meas *m);
// changed residual elements over changed input bytes for pairs with at most 16 changed bytes; 0 when none
double dm_pool_amplification(const dm_dsl *p, const dm_sample *s, size_t n);
// blocks of R elements holding at least one byte that differs from the parent
int dm_pool_touched_blocks(int w, int R, const uint8_t *cur, const uint8_t *parent);

// #endregion

// #region pool files

#define DM_POOL_BUILDER "pools-1"

// keep/discovery/q4.u32: sorted snapshot ids of the Q4 adapter workloads, "DMQ4SN01", u32 count, ids
int dm_pool_q4_load(const char *root, uint32_t **ids, size_t *n);
int dm_pool_q4_write(const char *root, const uint32_t *ids, size_t n, dm_error *err);
int dm_pool_q4_has(const uint32_t *ids, size_t n, uint32_t snap);
struct dm_db;
// rebuilds the list from the workloads table; returns the count or a negative error
long dm_pool_q4_refresh(struct dm_db *db, const char *root, dm_error *err);

typedef struct dm_pool_info {
	size_t n, train, promo, release, test;
	uint32_t promo_families, release_families, train_families;
	char signature[65];
} dm_pool_info;

// reads weights.f32 (n floats), the split and family bytes of every record and pool.json's signature
int dm_pool_open(const char *dir, float **weights, uint8_t **split, uint32_t **family, dm_pool_info *in,
	dm_error *err);

// #endregion

// #region builders

typedef struct dm_pool_snap {
	const dm_mem *cur, *parent, *module_img;
	const dm_alloc_map *live;
	uint64_t bin_id;
	uint32_t snap_id, family, workload;
	uint8_t split;
	const dm_m13_rec *m13; // sidecar records, NULL when absent
	size_t nm13;
	const uint64_t *reads; // reads per page (access), NULL otherwise
	size_t nreads;
	const float *rate;     // change rate per page (mutation), 0 skips the page
	size_t nrate;
	double hot_frac;       // access: pages covering this share of the workload's reads (0.99)
} dm_pool_snap;

typedef struct dm_pool_build dm_pool_build;

dm_pool_build *dm_pool_build_new(int kind, const char *dir, size_t family_cap, dm_error *err);
dm_pool_build *dm_pool_build_open(int kind, const char *dir, size_t family_cap, size_t resume_n,
	size_t resume_sources, dm_error *err);
int dm_pool_build_sync(dm_pool_build *b, size_t *n, size_t *sources);
void dm_pool_build_free(dm_pool_build *b);
// prices the snapshot and stages the pages that qualify; split 2 (test) is skipped without a read
int dm_pool_build_add(dm_pool_build *b, const dm_pool_snap *s, dm_error *err);
// applies the family cap, writes pool.bin, weights.f32, pool.fmt and pool.json (in that order, tmp
// then rename for the first two); returns the kept sample count in *kept
int dm_pool_build_finish(dm_pool_build *b, size_t *kept, dm_error *err);
size_t dm_pool_build_staged(const dm_pool_build *b);
// changed-page counts over a chain: chg[p]++ for every row with 1 <= changed <= 4096, *boundaries++
void dm_pool_rates_add(uint16_t *chg, uint32_t npages, const dm_row *rows, size_t nrows);

struct dm_db;
// the whole build from the database: `derived pools build`; which is "access", "mutation" or "all"
int dm_pools_build(struct dm_db *db, const char *which, dm_error *err);

// #endregion

#endif
