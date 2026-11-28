#ifndef DM_SCHEDULER_H
#define DM_SCHEDULER_H

#include "db.h"
#include "govern.h"

enum
{
	DM_SLOT_CPU,
	DM_SLOT_FETCH,
	DM_SLOT_DYN,
	DM_SLOT_GPU,
	DM_SLOT_UPLOAD,
	DM_NSLOT
};

typedef struct dm_sched dm_sched;

typedef struct dm_job {
	int64_t id;  // rowid in the stage's table
	int64_t ref; // jobs.ref, 0 for other tables
	char owner[40];
	int deferred;  // run sets 1 when a shard flush completes the job
	int release_s; // run sets > 0 to hand the job back without counting an attempt
} dm_job;

typedef struct dm_stage {
	const char* name;
	int slot;
	int take_cpu;                     // also holds one cpu slot while running (dyn)
	unsigned pause_bit;               // governor bit that pauses the stage
	int max_parallel;                 // 0 = limited by the slot only
	const char *table, *from, *extra; // generic claim: rows of `from` where `extra` holds
	int (*claim)(dm_sched* s, dm_db* db, const dm_cfg* cfg, dm_job* j); // overrides the generic one
	int (*run)(dm_sched* s, dm_db* db, dm_job* j, dm_error* err);
	int (*finish)(dm_sched* s, dm_db* db, dm_job* j, int rc, dm_error* err); // NULL: default
	void* u;
} dm_stage;

dm_sched* dm_sched_new(const char* db_path);
void dm_sched_free(dm_sched* s);
int dm_sched_register(dm_sched* s, const dm_stage* st);
void dm_sched_register_defaults(dm_sched* s); // the real pipeline (stages.c)

// one dispatch pass: reads settings and pauses, claims what fits, starts job threads
int dm_sched_tick(dm_sched* s, dm_db* db);
void dm_sched_set_gov_mask(dm_sched* s, unsigned mask);
void dm_sched_set_stop(dm_sched* s, int stop); // 1 graceful (no new claims), 2 now
int dm_sched_active(dm_sched* s);
int dm_sched_wait_idle(dm_sched* s, double timeout_s); // 1 idle, 0 timed out
int dm_sched_not_built(dm_sched* s, const char* stage);
void dm_sched_renew_leases(dm_sched* s, dm_db* db, int ttl_s);

const dm_cfg* dm_sched_cfg(dm_sched* s);
unsigned dm_sched_gov_mask(dm_sched* s);
int dm_sched_run_id(dm_sched* s);
void dm_sched_set_run_id(dm_sched* s, int run);
void dm_sched_own_lock(dm_sched* s, int delta);
int dm_sched_own_lock_held(dm_sched* s);
int dm_sched_slots_used(dm_sched* s, int slot);
// bytes per second of the engine's own traffic, which the net governor subtracts
int64_t dm_sched_own_rate(const dm_cfg* c, int fetching, int uploading, int restoring);

#define DM_LEASE_TTL 600

// the daemon: pidfile lock, recovery, the loop, graceful stop; returns the process exit code
// EX_TEMPFAIL: the unit's Restart=on-failure brings the daemon back on whatever binary is built
#define DM_EXIT_RESTART 75
int dm_daemon_run(int foreground);
// the stopped daemon's exit status: DM_EXIT_RESTART when `derived restart` asked for it, else 0;
// clears the stop and restart keys and records daemon:state
int dm_daemon_exit_code(dm_db* db);

#endif
