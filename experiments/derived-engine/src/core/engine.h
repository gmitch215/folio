#ifndef DM_ENGINE_H
#define DM_ENGINE_H

#include <stddef.h>
#include <stdint.h>

// #region constants

#define DM_SCHEMA 2
#define DM_PAGE 4096u

// stable predictor ids; DM_P_RAW stays last
enum dm_pred
{
	DM_P_ZERO = 0, // page is all zero (or one constant byte: DM_P_CONST)
	DM_P_CONST,
	DM_P_MODULE,   // exceptions against the instantiate-time image at the same address
	DM_P_TEMPORAL, // exceptions against the parent snapshot
	DM_P_TDELTA,   // rice of byte - parent byte
	DM_P_MATCH,    // exceptions against parent at a block-matched offset (16-byte anchors)
	DM_P_LUT,      // exceptions against a per-region transfer function of the parent byte
	DM_P_STRIDE1,  // rice of byte - previous byte
	DM_P_STRIDEC,  // rice of byte - byte at lag C (discovered channel count, 1..8)
	DM_P_UP,       // rice of byte - byte at lag S (discovered row stride)
	DM_P_MED,      // rice of byte - LOCO-I median of (lag C, lag S, lag S+C)
	DM_P_W32,      // rice of zigzag(u32 word - previous u32 word), 1024 words
	DM_P_W64,      // rice of zigzag(u64 word - previous u64 word), 512 words
	DM_P_ZSTD1,    // zstd level 1 of the page alone (schema 2)
	DM_P_RAW,
	DM_NPRED
};

#define DM_NFEAT 12

// dm_row.flags
#define DM_ROW_KEYFRAME 0x01u // inter-page predictors disallowed (every 8th page)
#define DM_ROW_PARENT 0x02u   // a parent snapshot exists for this page
#define DM_ROW_ALLOC 0x04u    // liveness came from a recognised allocator
#define DM_ROW_VERIFIED 0x08u // best representation round-tripped byte-exact
#define DM_ROW_SAMPLED 0x10u  // a dm_sample was written for this page
#define DM_ROW_INIT 0x20u     // row describes the instantiate image, not a snapshot

// #endregion

// #region memory

// sparse linear memory: pages[i] == NULL means page i is all zero
typedef struct dm_mem {
	uint64_t size;   // bytes (multiple of 64 KiB for real memories)
	uint32_t npages; // size / DM_PAGE
	uint8_t** pages; // npages pointers, each DM_PAGE bytes or NULL
	void* pool;      // owner of page storage (implementation detail)
} dm_mem;

int dm_mem_init(dm_mem* m, uint64_t size);
uint8_t* dm_mem_page_rw(dm_mem* m, uint32_t page);          // allocates a zero page on demand
const uint8_t* dm_mem_page(const dm_mem* m, uint32_t page); // NULL for zero
void dm_mem_free(dm_mem* m);

// #endregion

// #region rows and samples

// one priced page; exactly 112 bytes, written raw to keep/rows (little-endian, packed as declared)
typedef struct dm_row {
	uint64_t bin_id;         // binaries.id
	uint32_t snap_id;        // snapshots.id, 0 for the instantiate image
	uint32_t page;           // page index in the memory
	uint32_t family;         // families.id at pricing time
	uint16_t cost[DM_NPRED]; // bytes, exact coded size incl. headers; 4100 = unusable
	uint16_t live;           // live bytes (4096 when liveness unknown)
	uint16_t changed;        // bytes differing from parent page; 0xFFFF when no parent
	uint16_t h0_milli;       // order-0 entropy of live bytes, bits per byte x 1000
	uint8_t best;            // argmin cost (ties: lower id)
	uint8_t flags;           // DM_ROW_*
	uint8_t split;           // 0 train, 1 validation, 2 test
	uint8_t pad;
	float feat[DM_NFEAT]; // selector features from 256 sampled live bytes (see price.c)
} dm_row;

_Static_assert(sizeof(dm_row) == 112, "dm_row must stay 112 bytes");

// discovery sample: the page, the page before it, the parent snapshot's page and the module image's
typedef struct dm_sample {
	uint64_t bin_id;
	uint32_t snap_id;
	uint32_t page;
	uint32_t family;
	uint16_t best_cost;
	uint8_t best;
	uint8_t split;
	uint16_t lag_c; // discovered channel count for the region (0 unknown)
	uint16_t lag_s; // discovered row stride for the region (0 unknown)
	uint8_t has_parent;
	uint8_t has_module;
	uint8_t pad[2];
	uint8_t cur[DM_PAGE];
	uint8_t left[DM_PAGE];   // zero-filled when the page is the first of its region
	uint8_t parent[DM_PAGE]; // zero-filled when has_parent == 0
	uint8_t module[DM_PAGE]; // instantiate image at the same page; zero-filled when has_module == 0
} dm_sample;

_Static_assert(sizeof(dm_sample) == 32 + 4 * DM_PAGE, "dm_sample must stay 16,416 bytes");

typedef struct dm_row_sink {
	int (*put)(struct dm_row_sink* s, const dm_row* r);
	void* u;
} dm_row_sink;

typedef struct dm_sample_sink {
	int (*put)(struct dm_sample_sink* s, const dm_sample* x);
	void* u;
} dm_sample_sink;

// #endregion

// #region growable buffer and errors

typedef struct dm_buf {
	uint8_t* p;
	size_t n, cap;
} dm_buf;

int dm_buf_put(dm_buf* b, const void* p, size_t n);
int dm_buf_printf(dm_buf* b, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void dm_buf_free(dm_buf* b);

// every fallible function returns 0 on success or a negative DM_E* code, with detail in err
enum dm_err
{
	DM_OK = 0,
	DM_EINVAL = -1, // malformed input
	DM_ENOMEM = -2,
	DM_EIO = -3,
	DM_ELIMIT = -4,  // a configured cap was hit
	DM_EREFUSE = -5, // a safety check refused the operation
	DM_ESUB = -6,    // a subprocess failed
	DM_ENOTSUP = -7,
	DM_EDISCARD =
		-8 // a deliberate rejection: the job ends discarded with its reason, never retried
};

typedef struct dm_error {
	int code;
	char msg[256];
} dm_error;

// #endregion

// #region static analysis (wasm.c, minhash.c)

typedef struct dm_seg {
	uint32_t mem; // memory index
	int placed;   // 1 when the offset is a constant expression we could evaluate
	uint64_t offset;
	uint32_t len;
	size_t file_off; // offset of the bytes in the module
} dm_seg;

typedef struct dm_static dm_static; // opaque

// parse a module; never reads outside [buf, buf+len); malformed input gives DM_EINVAL with detail
// and still sets *out to a record with parse_ok=0 (the caller frees it and stores it, so a
// malformed binary is recorded rather than dropped); other errors leave *out NULL
int dm_static_analyze(const uint8_t* buf, size_t len, dm_static** out, dm_error* err);
void dm_static_free(dm_static* s);
int dm_static_to_json(const dm_static* s, dm_buf* out); // one NDJSON line, no trailing newline
int dm_static_runnable(const dm_static* s, char* how, size_t how_len); // 1 runnable, 0 not; reason
const uint32_t* dm_static_minhash(const dm_static* s);                 // 64 values
uint64_t dm_static_initial_memory(const dm_static* s); // bytes of memory 0's minimum, 0 if none
size_t dm_static_segments(const dm_static* s, const dm_seg** segs);
int dm_static_stack_pointer(const dm_static* s, uint64_t* val); // 1 when the value is known, else 0

// instantiate-time image of memory 0 (active, placed segments only); sparse, so huge minimums are
// cheap
int dm_static_init_image(
	const uint8_t* buf, size_t len, const dm_static* s, dm_mem* out, dm_error* err
);

void dm_minhash_sketch(
	const uint64_t* hs, size_t n, uint32_t out[64]
);                                                               // 64-slot sketch of a hash set
double dm_minhash_jaccard(const uint32_t* a, const uint32_t* b); // estimate from 64 values

// #endregion

// #region dynamic runs (dyn.c, coredump.c)

typedef struct dm_dyn_cfg {
	const char* wasmtime;           // absolute path to the wasmtime binary
	const char* docker;             // "docker"
	const char* image;              // "ubuntu:24.04"
	const char* out_dir;            // ROOT/spool/snap/<run>, created by the caller
	int timeout_s;                  // per wasmtime invocation (30)
	uint64_t max_memory;            // bytes (1 GiB)
	int fuel_lo_log2, fuel_hi_log2; // 20, 34
	int growth_steps;               // growth ladder steps (8)
	const char* cache_dir; // optional: a wasmtime compile cache shared by one binary's runs
	int compile_s;         // with cache_dir: the limit on the first compile (600)
} dm_dyn_cfg;

typedef struct dm_snap_info {
	char path[512]; // coredump file
	int ladder;     // 0 fuel, 1 growth, 2 determinism replay
	uint64_t fuel;
	uint64_t mem_limit;
	int parent; // index of the parent snapshot in the result, -1 for none
} dm_snap_info;

typedef struct dm_dyn_result {
	char input[32];
	uint32_t ingress_bytes; // bytes supplied (args + stdin)
	int exited;             // 1 when the run finished without a trap at some budget
	int exit_status;
	uint64_t last_trapped_fuel;
	int determinism; // 1 identical, 0 differs, -1 not run
	uint32_t det_pages_differ;
	size_t nsnaps;
	dm_snap_info* snaps;
	double wall_s;
	char note[256];
} dm_dyn_result;

int dm_dyn_run(
	const dm_dyn_cfg* cfg, const char* wasm_path, const char* input_name, dm_dyn_result* res,
	dm_error* err
);
void dm_dyn_result_free(dm_dyn_result* r);
int dm_dyn_result_to_json(const dm_dyn_result* r, dm_buf* out);
int dm_coredump_load(const char* path, dm_mem* out, dm_error* err);
// memory `index` of a coredump with several memories (the M13 access profile's counter memory)
int dm_coredump_load_mem(const char* path, uint32_t index, dm_mem* out, dm_error* err);

// #endregion

// #region allocator recognition and pricing (alloc.c, codec.c, price.c)

// live/dead byte ranges of a snapshot; ranges are sorted, disjoint, and cover only dead bytes
typedef struct dm_alloc_map {
	char family[32];   // dlmalloc, emmalloc, tinyimg-list, boundary-tag, ... or "none"
	char mode[16];     // "inferred" or "authoritative" (a manifest's heap_base)
	double confidence; // 0..1
	uint64_t dead_bytes;
	size_t nranges;
	uint64_t (*ranges)[2]; // [start, end) of dead bytes
	size_t nblocks;        // live allocator blocks when the recognizer knows them, else 0
	uint64_t (*blocks)[2]; // [start, end) of each live block's payload, sorted
	// address census: the chain's first byte, live payload bytes, chunk headers and footers, the
	// end of the last live byte, the bytes after it, and the size of a free last chunk (the top)
	uint64_t heap_base_used, live_bytes, meta_bytes, a_max, trailing_free, top_bytes;
} dm_alloc_map;

// manifest.json values for one snapshot; each has_* flag says the key was present
typedef struct dm_alloc_hint {
	int has_heap_base, has_brk, has_stack, has_mstate, has_align;
	uint64_t heap_base, brk, stack_lo, stack_hi, mstate, malloc_alignment;
} dm_alloc_hint;

int dm_alloc_recognize(const dm_mem* m, const dm_static* s, dm_alloc_map* out, dm_error* err);
// with a hint that has heap_base the chain starts there and every other key must agree, else
// DM_EREFUSE
int dm_alloc_recognize_hint(
	const dm_mem* m, const dm_static* s, const dm_alloc_hint* hint, dm_alloc_map* out, dm_error* err
);
void dm_alloc_map_free(dm_alloc_map* a);

typedef struct dm_price_cfg {
	uint64_t bin_id;
	uint32_t snap_id;
	uint32_t family;
	uint8_t split;
	int sample_threshold; // write a dm_sample when best cost > this
	int verify; // 0 off, 1 every live page, N > 1 a deterministic 1 in N (hash of bin, snap, page)
	int time_decode_every;           // time decoders on 1 page in N (0 = never)
	const dm_alloc_map* parent_live; // liveness of the parent snapshot (match anchors), or NULL
} dm_price_cfg;

typedef struct dm_price_stats {
	uint64_t pages, live_pages, dead_pages, zero_pages;
	uint64_t raw_bytes;
	uint64_t cost_oracle; // sum of best cost (dead pages cost 4)
	uint64_t
		cost_exact; // best of exact tiers only (zero, const, module, temporal, match, lut, raw)
	uint64_t cost_zstd1;      // per-page zstd-1 (+4 header), every page live
	uint64_t cost_zstd1_live; // per-page zstd-1, dead pages 4
	uint64_t cost_by_pred[DM_NPRED];
	uint64_t best_count[DM_NPRED];
	uint64_t verified, verify_failures;
	uint64_t changed_hist[13]; // k buckets: 0, 1, 2-3, 4-7, ..., 1024-2047, 2048-4096
	double decode_ns_median[DM_NPRED];
	uint64_t samples_written;
} dm_price_stats;

// module_img may be NULL (treated as all zero); parent may be NULL; live may be NULL (all live)
int dm_price_snapshot(
	const dm_price_cfg* cfg, const dm_mem* cur, const dm_mem* parent, const dm_mem* module_img,
	const dm_alloc_map* live, dm_row_sink* rows, dm_sample_sink* samples, dm_price_stats* st,
	dm_error* err
);

// exact codec for one page under one predictor; ctx carries lags and references
typedef struct dm_codec_ctx {
	const uint8_t* left;   // previous page (DM_PAGE) or NULL
	const uint8_t* parent; // parent page or NULL
	const uint8_t* module; // module image page or NULL
	const uint8_t* live;   // DM_PAGE liveness mask (1 live) or NULL
	uint16_t lag_c, lag_s;
	const uint8_t* lut; // C*256 transfer table or NULL
	int32_t match_off;  // offset into parent memory for DM_P_MATCH
	const dm_mem* parent_mem;
	uint32_t page;
	// the memory being coded, so lags longer than one page read earlier pages; reads before the
	// page's keyframe (page & ~7) return 0, which keeps every decode chain within 8 pages
	const dm_mem* cur_mem;
} dm_codec_ctx;

// #endregion

// #region periodic stage entry points (the scheduler calls these; weak stubs return DM_ENOTSUP)

// one bounded unit of discovery work (about 60 s); reads samples under root/keep/samples (or
// root/keep/lab when lab != 0) and writes root/keep/discovery and root/keep/catalog.json
int dm_discovery_tick(const char* root, int lab, dm_error* err);
int dm_analysis_run(const char* rows_dir, const char* out_json, dm_error* err);
int dm_codegen_probe(
	const char* node, const char* script, const char* wasm, const char* mode, uint64_t as_bytes,
	dm_buf* out, dm_error* err
);

// #endregion

// #region codec

int dm_codec_cost(int pred, const uint8_t* page, const dm_codec_ctx* c); // bytes, 4100 if n/a
int dm_codec_encode(int pred, const uint8_t* page, const dm_codec_ctx* c, dm_buf* out);
int dm_codec_decode(int pred, const uint8_t* enc, size_t n, const dm_codec_ctx* c, uint8_t* page);

// #endregion

#endif
