#ifndef DM_ADAPT_H
#define DM_ADAPT_H

#include "db.h"
#include "scheduler.h"

// workload adapters: a registry of adapters under ROOT/adapters, a
// sandboxed run per (adapter, size), and ingestion of the run's manifest into snapshots and rows

#define DM_LADDER_ADAPT 5
#define DM_ADAPT_MAX_BOUNDARIES 64
#define DM_ADAPT_MAX_MODULES 16
#define DM_ADAPT_MAX_MEMORIES 8

enum
{
	DM_MEM_GUEST,
	DM_MEM_COUNTERS,
	DM_MEM_SCAFFOLD
};
enum
{
	DM_CMP_SELF,
	DM_CMP_SHA256,
	DM_CMP_NUMERIC,
	DM_CMP_STRUCTURAL
};

#define DM_ADAPT_PATH 512
// an adapter run that exits with this code rejects the workload by design (nowaset: the package
// tests never instantiate the module); the job ends discarded
#define DM_ADAPT_EXIT_NOT_APPLICABLE 4

typedef struct dm_adapt_module {
	char id[49], sha[65], role[16];
	char file[DM_ADAPT_PATH]; // module.wasm (primary) or modules/<id>.wasm when shipped, else empty
} dm_adapt_module;

typedef struct dm_adapt_memory {
	char id[49];
	int module, index, kind, shared;
} dm_adapt_memory;

typedef struct dm_adapt_boundary {
	int seq;
	char name[49];
	char path[DM_ADAPT_MAX_MEMORIES]
			 [DM_ADAPT_PATH]; // per memory, absolute in the output dir; "" absent
	double t_ms;
	int64_t ops;
} dm_adapt_boundary;

typedef struct dm_adapt_manifest {
	int version;
	char adapter[65], size[2], family[128], domain[64], provenance[24], host[64];
	int nmod, nmem, nb;
	dm_adapt_module mod[DM_ADAPT_MAX_MODULES];
	dm_adapt_memory mem[DM_ADAPT_MAX_MEMORIES];
	dm_adapt_boundary b[DM_ADAPT_MAX_BOUNDARIES];
	int ok, compare;
	char check[256], output[DM_ADAPT_PATH], golden[256];
	double tolerance;
	uint32_t nsites;
	char* json;     // metrics, correctness, host, identity and modules, malloc'd
	char* identity; // identity object as JSON, malloc'd ("{}" when absent)
} dm_adapt_manifest;

// about 300 KB: callers allocate it (dm_adapt_manifest_new) rather than put it on a thread stack
dm_adapt_manifest* dm_adapt_manifest_new(void);
int dm_adapt_manifest_load(const char* outdir, dm_adapt_manifest* m, dm_error* err);
void dm_adapt_manifest_free(dm_adapt_manifest* m); // frees the JSON fields, not m

// 1 the output matches the adapter's pinned golden file, -1 it does not, 0 the check cannot be
// recomputed (self-reported or structural)
int dm_adapt_verify(const dm_adapt_manifest* m, const char* adapters_dir, char* why, size_t n);

// Q4 needs a check the engine recomputed (verified 1) and at least q2_pages pages changed between
// the first and last boundary; sem is 1 for a recomputed pass, 2 for a self-reported pass, 0
// otherwise. Every other run is Q2 or Q1 by the same page cut
int dm_adapt_q(int ok, int verified, uint32_t pages_changed, uint32_t q2_pages, int* sem);

typedef struct dm_adapt_result {
	int64_t workload, run_dyn, binary;
	int q, sem, verified, nsnaps;
	uint32_t pages_changed, max_changed, peak_pages;
} dm_adapt_result;

// ingests an output directory inside ROOT/spool; ajob > 0 must match the manifest's adapter and
// size
int dm_adapt_ingest(
	dm_db* db, const char* outdir, int run, int64_t ajob, dm_adapt_result* r, dm_error* err
);

// loads ROOT/adapters/*/adapter.json (ids starting with _ are skipped) into the adapters table and
// enqueues one adapt job per size, plus one profile job per profile-capable adapter (smallest size)
int dm_adapt_sync(dm_db* db, const char* dir, int* nadapters, int* njobs, dm_error* err);
// U(w) = (4D + 3F + Q + A) / (T + 0.1 S) per adapter, from the workloads seen so far
void dm_adapt_reprioritize(dm_db* db);

// stage hooks, registered in stages.c
// a failed run's spool dir is scratch; its log tail goes to
// keep/adapt/failed/<id>-<size>[-profile].log
#define DM_ADAPT_LOG_TAIL 65536
int dm_adapt_keep_log(
	const char* log, const char* adapter, const char* size, int profile, char* kept, size_t n,
	dm_error* err
);

// the adapt claim re-runs sync when any adapters/<id>/adapter.json appears, changes or goes away,
// checked at most every DM_ADAPT_SYNC_S seconds; the signature lives in ctl key adapt_sig
#define DM_ADAPT_SYNC_S 60
uint64_t dm_adapt_signature(const char* dir); // 0 when dir cannot be opened
int dm_adapt_autosync(
	dm_db* db, const char* dir, int* nadapters, int* njobs, dm_error* err
); // 1 synced, 0 unchanged

int dm_adapt_claim(dm_sched* s, dm_db* db, const dm_cfg* cfg, dm_job* j);
int dm_adapt_run(dm_sched* s, dm_db* db, dm_job* j, dm_error* err);

// runs ROOT/adapters/tools/hydrate.sh <id> <status> (its own net lock and one bounded attempt) and
// records the JSON status line; a failure discards the adapter's pending adapt jobs, a later
// success brings them back; step "lock" (net lock busy for 30 min) hands the job back without an
// attempt
#define DM_HYDRATE_TIMEOUT_S 4500
int dm_hydrate_run(dm_sched* s, dm_db* db, dm_job* j, dm_error* err);

// the sandbox argv for a run (exposed for the test); returns argc, 0 when it does not fit
int dm_adapt_argv(
	const char* root, const char* id, const char* size, const char* out, const char* profile_module,
	const char* name, int rootless, char** argv, int cap, char* buf, size_t bufn
);

#endif
