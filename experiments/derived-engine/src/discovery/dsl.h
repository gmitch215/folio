#ifndef DM_DSL_H
#define DM_DSL_H

#include "engine.h"

// #region rng

typedef struct dm_rng {
	uint64_t s;
} dm_rng;

static inline void dm_rng_seed(dm_rng* r, uint64_t seed) {
	r->s = seed * 0x9E3779B97F4A7C15ull + 0x2545F4914F6CDD1Dull;
	if (!r->s) r->s = 1;
}

static inline uint64_t dm_rng_next(dm_rng* r) {
	uint64_t x = r->s;
	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	r->s = x;
	return x * 0x2545F4914F6CDD1Dull;
}

static inline uint32_t dm_rng_below(dm_rng* r, uint32_t n) {
	return n ? (uint32_t) ((dm_rng_next(r) >> 32) % n) : 0;
}

// #endregion

// #region program

#define DM_DSL_MAXTOK 12
#define DM_DSL_LAGMAX 512      // element lag limit (4096 bytes at w = 8)
#define DM_DSL_REF_PAR_BYTES 0 // B_refs charged per page that reads par[]; see dsl.c

enum dm_dsl_op
{
	DSL_LAG,   // arg: lag in elements
	DSL_LC,    // byte lag C (sample lag_c)
	DSL_LS,    // byte lag S (sample lag_s)
	DSL_LSMC,  // byte lag S - C
	DSL_LSPC,  // byte lag S + C
	DSL_PAR,   // par[i]
	DSL_PARM,  // par[i-1]
	DSL_PARP,  // par[i+1]
	DSL_MOD,   // mod[i]; reads zero when the sample has no module page
	DSL_CONST, // arg: constant
	DSL_ADD,
	DSL_SUB,
	DSL_XOR,
	DSL_AND,
	DSL_OR,
	DSL_SHL,
	DSL_SHR,
	DSL_MUL,
	DSL_MIN,
	DSL_MAX,
	DSL_AVG,
	DSL_MED3,
	DSL_SEL, // select(c, t, f) = c != 0 ? t : f
	DSL_NOP
};

#define DSL_FIRST_BIN DSL_ADD
#define DSL_FIRST_TER DSL_MED3

typedef struct dm_tok {
	uint8_t op;
	uint64_t arg;
} dm_tok;

typedef struct dm_dsl {
	uint8_t w; // element width in bytes: 1, 2, 4 or 8
	uint8_t n; // tokens
	dm_tok t[DM_DSL_MAXTOK];
} dm_dsl;

int dm_dsl_arity(int op);
const char* dm_dsl_opname(int op);
uint64_t dm_dsl_mask(int w);
// stack discipline, ranges, one result; 1 valid, 0 not
int dm_dsl_valid(const dm_dsl* p);
int dm_dsl_uses_mod(const dm_dsl* p);
int dm_dsl_uses_par(const dm_dsl* p);
// constant folding, commutative operand order, constants masked to the width; returns 0
int dm_dsl_canon(dm_dsl* p);
uint64_t dm_dsl_hash(const dm_dsl* p); // of the canonical form
int dm_dsl_nops(const dm_dsl* p);      // decode cost estimate by op count (leaf loads weigh 1)

int dm_dsl_print(const dm_dsl* p, char* out, size_t n);
int dm_dsl_parse(const char* s, dm_dsl* p, dm_error* err);

// compact encoding: header byte, one byte per token, LEB128 argument for lags and constants;
// |d| is the structure bytes and |theta_d| the argument bytes
int dm_dsl_encode(const dm_dsl* p, uint8_t* out, size_t cap, size_t* structure, size_t* theta);
int dm_dsl_decode(const uint8_t* buf, size_t n, dm_dsl* p);

void dm_dsl_random(dm_rng* r, int w, int maxtok, int lag_cap, dm_dsl* out);
void dm_dsl_random_leaf(dm_rng* r, int w, int lag_cap, dm_tok* out);
uint64_t dm_dsl_apply(int op, uint64_t a, uint64_t b, uint64_t c, int w);

// #endregion

// #region evaluation and cost

// what a program may read besides the page itself; left is NULL on a keyframe page (page % 8 == 0),
// parent is NULL without a parent snapshot and module without a module image
typedef struct dm_dsl_ctx {
	const uint8_t *left, *parent, *module;
	uint16_t lag_c, lag_s;
} dm_dsl_ctx;

void dm_dsl_ctx_of(const dm_sample* s, dm_dsl_ctx* c);

// scalar reference: prediction of element i; reads only bytes before element i of cur
uint64_t dm_dsl_predict_elem(const dm_dsl* p, const dm_dsl_ctx* c, const uint8_t* cur, int i);
void dm_dsl_predict(const dm_dsl* p, const dm_dsl_ctx* c, const uint8_t* cur, uint64_t* pred);
// zigzag residuals at the program's width; DM_PAGE / w values
void dm_dsl_residuals(const dm_dsl* p, const dm_dsl_ctx* c, const uint8_t* cur, uint64_t* zz);

// rice with escape at width w: L = 15 (w 1, 2), 31 (w 4), 63 (w 8); B = 8w; k in [0, 8w)
int dm_dsl_rice_L(int w);
uint32_t dm_dsl_rice_bits(const uint64_t* zz, int n, int w, int* kbest);
static inline int dm_dsl_bytes(uint32_t bits) {
	return (int) ((bits + 7) / 8) + 2;
}
uint32_t dm_dsl_ref_bits(const dm_dsl* p, const dm_sample* s); // reference path: residual bits

int dm_dsl_encode_page(
	const dm_dsl* p, const dm_dsl_ctx* c, const uint8_t* cur, uint8_t slot, dm_buf* out
);
int dm_dsl_decode_page(
	const dm_dsl* p, const dm_dsl_ctx* c, const uint8_t* enc, size_t n, uint8_t* page
);

// #endregion

// #region screening (CPU and CUDA)

enum
{
	DM_PATH_AUTO,
	DM_PATH_SCALAR,
	DM_PATH_AVX2,
	DM_PATH_AVX512
};

int dm_screen_path_ok(int path);
int dm_screen_path_resolve(int path);
// bits[p * ns + s] is the coded residual bits of program p on sample s
int dm_screen_cpu(
	int path, int nthreads, const dm_dsl* progs, size_t np, const dm_sample* samples, size_t ns,
	uint32_t* bits
);

// CUDA entry points (cuda/screen.cu; weak stand-ins in search.c return DM_ENOTSUP)
typedef struct dm_gpu_info {
	char name[64];
	uint64_t mem_total, mem_free, mem_used_by_us;
	int power_mw; // -1 when unavailable
} dm_gpu_info;

int dm_gpu_init(uint64_t mem_cap, dm_error* err);
int dm_gpu_load(int slot, const dm_sample* samples, size_t ns, dm_error* err);
int dm_gpu_screen(int slot, const dm_dsl* progs, size_t np, uint32_t* bits, dm_error* err);
int dm_gpu_info_get(dm_gpu_info* gi);
void dm_gpu_shutdown(void);

// #endregion

// #region search

struct dm_catalog_entry;

typedef struct dm_search_cfg {
	uint64_t seed;
	int beam;               // population size (4096)
	int probe;              // probe set size for enumeration and semantic dedup (256)
	int prefilter;          // leading probe samples that screen children cheaply (48)
	int enum_max;           // exhaustive enumeration up to this many tokens (5)
	int level_cap;          // kept expressions per (width, size) (100000)
	int children;           // children per generation (2048)
	int use_gpu;            // 1: screen on the GPU when it initialised
	int nthreads;           // CPU screening threads
	int cpu_path;           // DM_PATH_*
	int widths;             // bit mask of widths to search: 1 << (log2 w)
	int lag_start, lag_max; // lag set widening: lag_start, doubled up to lag_max (8, 64)
	int widen_after;        // generations between widenings once enumeration is done (50)
	int promote_pages, promote_families; // 2000, 20
	uint64_t gpu_mem_cap;
	char ckpt_path[512]; // empty: no checkpoints
	double ckpt_every_s; // 900
} dm_search_cfg;

void dm_search_cfg_defaults(dm_search_cfg* c);

typedef struct dm_cand {
	dm_dsl d;
	uint64_t hash;
	int64_t gain;  // bytes saved on the train batch against the base catalog, minus |d| + |theta|
	uint32_t wins; // train samples where it beats the base catalog
	uint32_t nops;
	int64_t seen_at; // evaluation counter when it entered
	int64_t own;     // bytes saved on the train samples where it is the cheapest of the population
	uint64_t fp;     // hash of the cost row on the train batch
	uint16_t* row;   // cost in bytes on every train sample (0xFFFF none); owned by the search
	uint8_t fresh;   // not yet looked at by an observer
} dm_cand;

typedef struct dm_frontier_pt {
	dm_dsl d;
	int64_t gain;
	uint32_t nops;
	double decode_ns; // measured by verification, 0 until then
} dm_frontier_pt;

typedef struct dm_search dm_search;

// the sample arrays must outlive the search; probe is the first cfg.probe train samples after a
// family-stratified shuffle done by the caller (dm_search_order_probe)
dm_search* dm_search_new(const dm_search_cfg* cfg, dm_sample* train, size_t ntrain);
void dm_search_free(dm_search* s);
// moves a family-stratified probe set to the front of train (in place)
void dm_search_order_probe(dm_sample* train, size_t ntrain, int probe, uint64_t seed);
// one bounded unit of work of about budget_s seconds; budget_s <= 0 runs a single batch or
// generation, which makes a fixed number of steps reproducible for one seed
int dm_search_step(dm_search* s, double budget_s);
size_t dm_search_pop(
	const dm_search* s, dm_cand** out
); // sorted by owned bytes (cand.own), best first
size_t dm_search_frontier(const dm_search* s, const dm_frontier_pt** out);
double dm_search_elapsed(const dm_search* s);
uint64_t dm_search_evaluated(const dm_search* s);
uint64_t dm_search_page_evals(const dm_search* s); // program x sample evaluations
// loads cfg.ckpt_path when it exists; 1 resumed, 0 nothing to resume, negative on a bad file
int dm_search_resume(dm_search* s, dm_error* err);
int64_t dm_search_last_improvement(const dm_search* s); // unix time, 0 none
int dm_search_enum_done(const dm_search* s);
int dm_search_gpu_active(const dm_search* s);
int dm_search_save(const dm_search* s, const char* path, dm_error* err);
// screens programs on the train samples through the search's engine (GPU or CPU)
int dm_search_screen_train(dm_search* s, const dm_dsl* progs, size_t np, uint32_t* bits);

// total bytes saved over a sample set; cost is per sample bytes, base is each sample's best_cost
typedef struct dm_gain {
	int64_t saved; // sum of max(0, best_cost - cost)
	uint32_t wins;
	uint32_t families; // distinct families among the wins
} dm_gain;

void dm_gain_of(const uint32_t* bits, const dm_sample* samples, size_t ns, dm_gain* g);

// promotion pages needed in a validation batch that is `scale` of the validation split (0: as is)
uint32_t dm_promote_need(int promote_pages, double scale);
// ranks the population on validation samples, promotes by promote_pages and promote_families,
// verifies the promoted programs; *out is malloc'd
int dm_search_promote(
	dm_search* s, const dm_sample* val, size_t nval, size_t maxcheck, struct dm_catalog_entry** out,
	size_t* nout
);

// test seams: step, promotion, checkpoint and idle intervals of dm_discovery_tick, and a reset of
// its state (the defaults are 60, 600, 900 and 5 seconds)
void dm_discovery_internal_knobs(double step_s, double promote_s, double ckpt_s, double idle_s);
void dm_discovery_internal_reset(void);
// the batch sizes of a tick (4096 train, 2048 validation by default; 0 restores a default)
void dm_discovery_internal_batches(size_t train, size_t val);
// small search settings (beam 128, enumeration to size 3, widths 1 and 4) so a test turn is quick
void dm_discovery_internal_small(int on);
// the batch of tick slot idx (0 residual, 1 lab, 2 access, 3 mutation) and how many of its train
// samples came from the Q4 stratum; returns 1 when the slot is live
int dm_discovery_internal_batch(
	int idx, const dm_sample** train, size_t* ntrain, const dm_sample** val, size_t* nval,
	size_t* ntrain_q4
);
int dm_discovery_internal_stats(
	int idx, double* credit, double* own_s, uint64_t* turns, uint64_t* epoch
);
dm_search* dm_discovery_internal_search(int idx);
// samples the tick holds for validation, and how many of them are release families (always 0)
void dm_discovery_internal_loaded(int lab, size_t* nval, size_t* nrelease);
// scores programs on the train batch and merges them into the population as one enumeration batch
int dm_search_inject_internal(dm_search* s, const dm_dsl* progs, size_t np);
// the duplicate filter of the enumeration (evo 0) or of the evolution (evo 1); returns the kept
// count
size_t dm_search_dedupe_internal(dm_search* s, dm_dsl* progs, size_t np, int evo);
// one enumeration batch of one width index and size, as the enumeration hands it to the screen
int dm_search_absorb_internal(dm_search* s, dm_dsl* progs, size_t np, int wi, int level_n);
size_t dm_search_level_size_internal(const dm_search* s, int wi, int level_n);

// #endregion

// #region promotion and release families

// validation families split by a hash of the family id: promotion families feed the tick's
// automatic acceptance, release families are never loaded by the tick and are read only by
// dm_discovery_release_check, so continuous promotion cannot overfit them
int dm_family_is_release(uint32_t family);

// lowers best_cost to the zstd-1 cost of the page when that is cheaper: the incumbent a program
// must beat is min(catalog, zstd-1), and samples written before schema 2 carry the catalog only
void dm_discovery_incumbent(dm_sample* s);

// scores the programs of the catalog (keep/catalog.json, or keep/lab/catalog.json for lab) on the
// release families of the pool's validation split and writes keep/discovery[/lab]/release-NNNN.json
// with each program's savings on both halves; DM_OK without a file when there is no pool, catalog
// or release sample yet
int dm_discovery_release_check(const char* root, int lab, dm_error* err);
// checkpoints the live real-pool search and frees it, so another search (the M12 lab run) can own
// the GPU's sample slots; the next dm_discovery_tick resumes from the checkpoint. DM_OK when none
// is live
int dm_discovery_suspend(dm_error* err);
// one turn of the three searches (residual, access, mutation): the pool with the most credit steps
// for about 60 s, an epoch is 600 s of a pool's own search time. DM_OK with a short wait when none
// can run
int dm_discovery_turn(const char* root, dm_error* err);
// shares of the discovery thread's own time (0 turns a pool off); normalised over the pools that
// run
void dm_discovery_set_shares(int residual, int access, int mutation);
// credit bookkeeping of the turns, exposed for tests: the eligible pool with the most credit (-1
// none), and every eligible pool earning its share of dt while the chosen one pays dt
int dm_turn_pick(const double* credit, const int* eligible, size_t n);
void dm_turn_account(
	double* credit, const int* share, const int* eligible, size_t n, int chosen, double dt
);
// read-only copy of a checkpoint with the enumeration marked unfinished; 1 copied, 0 no usable
// source
int dm_search_seed_ckpt(
	const char* from, const char* to, double* elapsed, uint64_t* evaluated, dm_error* err
);
// milliseconds the search's last GPU attach took, and 1 when it holds the GPU's sample slots now
double dm_search_attach_ms(const dm_search* s);
int dm_search_gpu_owner(const dm_search* s);

// #endregion

// #region verify and catalog

typedef struct dm_verify_res {
	uint64_t pages_won, pages_ok, pages_bad; // pages it wins, round-tripped, mismatched
	uint64_t bytes_saved;                    // over the won pages, from the real encoded size
	uint64_t size_mismatch;                  // encoded length differs from the cost model
	double decode_ns;                        // median of the per-page medians of 5 runs
	uint32_t timed_pages;
	uint32_t families;
} dm_verify_res;

#define DM_VERIFY_TIMED_PAGES 256 // pages timed per program; the rest are only round-tripped

int dm_verify_program(const dm_dsl* p, const dm_sample* s, size_t ns, dm_verify_res* r);

typedef struct dm_catalog_entry {
	dm_dsl d;
	dm_verify_res v;
	int64_t gain_train, gain_val; // gain_val: savings on the promotion families only
	uint32_t wins_val, families_val;
	size_t bytes_program, bytes_theta;
} dm_catalog_entry;

int dm_catalog_write(
	const char* path, const dm_catalog_entry* e, size_t n, uint64_t epoch, dm_error* err
);

// #endregion

#endif
