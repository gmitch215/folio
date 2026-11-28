#ifndef DM_STAGE_H
#define DM_STAGE_H

#include "../../vendor/cjson/cJSON.h"
#include "db.h"
#include "dynq.h"
#include "io.h"
#include "scheduler.h"

// dm_discovery_tick, dm_analysis_run and dm_codegen_probe are declared in engine.h; the weak stubs
// in stubs.c return DM_ENOTSUP

// a dm_source rebuilt from the JSON stored in sources.spec; kv points into the cJSON tree
typedef struct dm_source_h {
	cJSON* root;
	dm_source src;
	dm_kv* kv;
} dm_source_h;

char* dm_source_to_json(const dm_source* s, int64_t max_bytes); // malloc'd
int dm_source_load(const char* json, dm_source_h* h, int64_t* max_bytes);

// resolver item sink: buffers items and writes each batch in its own short transaction, at most
// flush_s seconds or 500 items after the previous write
typedef struct dm_emit_ctx {
	dm_db* db;
	const char* source;
	double flush_s;
	int64_t added;
	dm_item* buf;
	int n;
	double last;
} dm_emit_ctx;
int dm_emit_item(void* u, const dm_item* it);
int dm_emit_flush(dm_emit_ctx* c);
void dm_source_h_free(dm_source_h* h);

// the pipeline stages, in dispatch order; also the discovery and analysis threads
void dm_stages_register(dm_sched* s);
int dm_stage_names(const char* const** names); // every stage name for status and progress

// the dyn claim with the per-family cap, exported for tests
int dm_claim_dyn(dm_sched* s, dm_db* db, const dm_cfg* cfg, dm_job* j);

// path of a binary in the spool: spool/bin/aa/<sha>.wasm
void dm_bin_path(char* out, size_t n, const char* sha);

// a binary's bytes from the spool, or ranged from its R2 pack when the spool copy is gone
int dm_binary_load(dm_db* db, int64_t id, dm_buf* out, dm_error* err);

// writes keep/snap_stats.jsonl and keep/groups.tsv, the two inputs dm_analysis_run reads next to
// keep/rows
int dm_analysis_inputs(dm_db* db, dm_error* err);
// the same two files for the synthetic modules, in keep/synthetic/ next to keep/synthetic/rows
int dm_analysis_inputs_synthetic(dm_db* db, dm_error* err);

// a priced snapshot may offer samples to the discovery pool only for a training or validation
// binary that is neither in the validation group nor synthetic
int dm_sample_allowed(int split, int validation, int synthetic);
// per-family bottom-k reservoir over keep/samples/pool.bin: no family holds more
// than 2% of sample_cap, the kept set of a family is uniform and does not depend on offer order.
// 1 admitted, 0 not kept, negative on error
int dm_sample_offer(dm_db* db, const dm_cfg* cfg, const dm_sample* x);
// removes every pool sample of the given snapshots and compacts the pool; *dropped is the count
int dm_sample_drop(dm_db* db, const int64_t* snaps, size_t nsnaps, int64_t* dropped);

// snapshots.ladder of the instantiate image of a binary (0 fuel, 1 growth, 2 replay, 3 imported)
#define DM_LADDER_INIT 4
// an imported capture in the training group: priced and sampled like corpus, rows in
// keep/rows-capture so no corpus or validation view reads them
#define DM_LADDER_CAPTURE 6
// an instantiate image is priced only when its data extent fits this many pages (256 MiB)
#define DM_INIT_MAX_PAGES 65536u

// pages of memory 0 up to the end of the last placed active data segment; 0 when there is none
uint32_t dm_init_extent(const dm_static* st);
// the first `pages` pages of an instantiate image as their own sparse memory
int dm_init_image_trim(const dm_mem* full, uint32_t pages, dm_mem* out, dm_error* err);
// one price job (ladder 4, snap_id 0 in its rows, DM_ROW_INIT set) for a parsed binary; 1 when
// created
int dm_init_snapshot_enqueue(dm_db* db, int64_t bin, uint32_t pages);

// R2 restores as own traffic (stages.c): the scheduler sets the rate from net_rate and adds active
// restores to the engine's own rate and lock state for the governor
void dm_restore_set_rate(int64_t net_rate);
int dm_restore_active(void);
int dm_restore_lock_held(void);

// a snapshot file: a wasmtime coredump, or a raw little-endian memory image named *.mem
int dm_snapshot_load(const char* path, dm_mem* out, dm_error* err);
// manifest.json beside a snapshot (importsnap.c): 1 valid, 0 absent, negative when malformed
int dm_manifest_load(const char* dir, dm_alloc_hint* h, dm_error* err);
// the same for one manifest file by its path
int dm_manifest_file(const char* path, dm_alloc_hint* h, dm_error* err);
int dm_alloc_recognize_snapshot(
	const char* snap_path, const dm_mem* m, const dm_static* s, dm_alloc_map* out, dm_error* err
);
// a raw memory image whatever its name (adapter counter memories)
int dm_raw_image_load(const char* path, dm_mem* out, dm_error* err);
// a snapshot reaped from the spool, written back to its path from its pack (the spool copy of the
// pack, else R2) and registered again; DM_OK at once when the file is there
int dm_snapshot_restore(dm_db* db, int64_t id, const char* path, dm_error* err);
// a snapshot path a stage may read or restore: inside ROOT, or absent (reap takes its directory
// too, and dm_snapshot_restore checks the path before it writes)
int dm_snapshot_path_ok(const char* path);
// discards pending dyn jobs of families with at least cap finished runs (the claim would never take
// them); returns the count, -1 on a database error. `derived requeue --stage dyn --error "family
// cap"` brings them back after family_cap is raised
int dm_dyn_discard_capped(dm_db* db, int cap);
// enqueues alloc jobs for priced snapshots without an allocator record: the per_family largest of
// each corpus family (every one when per_family <= 0) and every adapter run; returns the count, -1
// on a database error
int dm_alloc_backfill(dm_db* db, int per_family);
// the alloc stage: restores the snapshot if reaped, recognizes its allocator, adds "alloc" to its
// stats
int dm_alloc_run(dm_sched* s, dm_db* db, dm_job* j, dm_error* err);

// derived import-snapshots and derived gen-synthetic (importsnap.c); argv[0] is the command
int dm_import_snapshots_main(int argc, char** argv);
int dm_retag_snapshots_main(int argc, char** argv);
int dm_gen_synthetic_main(int argc, char** argv);

// inserts keep/discovery[/lab]/last.json into the discovery table (lab epochs as negative rows); 1
// when recorded
int dm_discovery_record(dm_db* db, int lab);

// the periodic bookkeeping of the daemon, one call per minute
void dm_cover_pass(dm_db* db);
// bytes of snapshot files one cover pass verifies against their sealed local packs
#define COVER_LOCAL_BUDGET ((int64_t) 2 << 30)
int dm_cover_local(dm_db* db, int64_t budget);

// #region workload quality (quality.c)

void dm_qcfg_load(dm_db* db, dm_qcfg* c);
// pages of a snapshot that differ from the module's instantiate image; -1 when either cannot be
// loaded
int64_t dm_q_pages_changed(const char* module_path, const char* snap_path);
// the dyn result's JSON with stdout and stderr bytes, fuel, env mask, pages changed and q added
int dm_q_result_json(
	const dm_dyn_result* r, const dm_dyn_obs* o, int64_t pages_changed, int q, dm_buf* out
);
// binaries.q from its runs, imported chains and instantiate image
int dm_q_update_binary(dm_db* db, int64_t bin);
// recomputes runs_dyn.q from the stored fields under the current cut-offs, then binaries.q
int dm_q_requalify(dm_db* db, int64_t* runs, int64_t* bins, dm_error* err);

// #endregion

// #region epoch checkpoints (checkpoint.c)

// hours of daemon uptime at which the engine writes a checkpoint
#define DM_CHECKPOINT_HOURS {6, 24, 72, 168}

// adds dt seconds of daemon uptime to the run's counter and returns the new total
int64_t dm_uptime_advance(dm_db* db, int run, double dt);
int64_t dm_uptime_get(dm_db* db, int run);
// writes reports/checkpoint-<hours>h.json, freezes keep/catalog/<hours>h/ and queues both for R2;
// DM_EREFUSE when the run already has that checkpoint
int dm_checkpoint_write(dm_db* db, int run, int hours, int64_t uptime_s, dm_error* err);
// writes every scheduled checkpoint the uptime has reached and the run lacks; returns how many
int dm_checkpoint_tick(dm_db* db, int run, int64_t uptime_s);

// #endregion

// text of derived/v1/README.md
const char* dm_readme_text(void);

#endif
