#ifndef DM_DB_H
#define DM_DB_H

#include "../../vendor/sqlite/sqlite3.h"
#include "engine.h"

// one connection per thread; never share a dm_db between threads
typedef struct dm_db {
	sqlite3* h;
} dm_db;

#define DM_DB_VERSION 11

// #region connection and statements

// opens (creating directories and the file), sets WAL and the 5 s busy timeout, migrates
int dm_db_open(const char* path, dm_db** out, dm_error* err);
void dm_db_close(dm_db* db);
int dm_db_version(dm_db* db);

// bind format, one char per placeholder: i int, l int64_t, d double, s text, n null,
// b blob (pointer then size_t length)
int dm_db_run(dm_db* db, const char* sql, const char* fmt, ...);
int64_t dm_db_changes(dm_db* db);
int64_t dm_db_last_id(dm_db* db);
typedef int (*dm_row_cb)(void* u, sqlite3_stmt* st); // nonzero stops the scan
int dm_db_each(dm_db* db, const char* sql, const char* fmt, dm_row_cb cb, void* u, ...);
int64_t dm_db_i64(dm_db* db, int64_t dflt, const char* sql, const char* fmt, ...);
// 0 and the text when a non-null row exists, 1 otherwise
int dm_db_str(dm_db* db, char* out, size_t n, const char* sql, const char* fmt, ...);
int dm_db_begin(dm_db* db); // BEGIN IMMEDIATE
int dm_db_commit(dm_db* db);
void dm_db_rollback(dm_db* db);
void dm_db_event(dm_db* db, const char* level, const char* fmt, ...)
	__attribute__((format(printf, 3, 4)));

// #endregion

// #region control table and settings

int dm_ctl_get(dm_db* db, const char* k, char* out, size_t n); // 0 found
int dm_ctl_put(dm_db* db, const char* k, const char* v);
int dm_ctl_del(dm_db* db, const char* k);
int64_t dm_ctl_i64(dm_db* db, const char* k, int64_t dflt);

enum
{
	DM_SET_INT,
	DM_SET_SIZE,
	DM_SET_ONOFF,
	DM_SET_ENUM,
	DM_SET_LIST,
	DM_SET_IDS,
	DM_SET_WINDOW,
	DM_SET_TZ,
	DM_SET_PROFILE
};

typedef struct dm_setting {
	const char *key, *def;
	int kind;
	int64_t lo, hi;
	const char* choices; // enum values or list members, comma separated
} dm_setting;

const dm_setting* dm_settings(size_t* n);
int dm_set_put(dm_db* db, const char* key, const char* val, dm_error* err);
int dm_set_get(dm_db* db, const char* key, char* out, size_t n); // -1 unknown key

typedef struct dm_cfg {
	int cpu_slots, fetch_parallel, dyn_parallel, pack_level, codegen_quota, analysis_every;
	int sample_threshold, max_attempts, family_cap, pack_age, shard_age, load_cap;
	int64_t net_rate, mem_cap, spool_cap, min_free_root, min_free_sys, pack_target, sample_cap;
	int64_t min_free_mem;
	int64_t shard_target, net_trip, gpu_other_cap;
	int gpu, lab, temp_trip, adapt_parallel, upload_parallel, m13_parallel, starve_ms;
	int night; // 1 while the night profile's overrides are applied
	char stages[256], reap_mode[8], dyn_inputs[256];
} dm_cfg;

int dm_cfg_load(dm_db* db, dm_cfg* c);
int dm_cfg_load_at(dm_db* db, dm_cfg* c, int64_t now);

// #endregion

// #region night profile

// sets TZ from night_tz; call before any thread starts (the daemon at startup, the CLI per command)
void dm_tz_init(dm_db* db);
// 1 while the night profile applies at `now`: night on, inside night_window (local time), and past
// any `night skip`; *until, when given, is the next moment that changes (0 with night off)
int dm_night_state(dm_db* db, int64_t now, int64_t* until);
// the end of the night window that is open at `now`, or of the next one
int64_t dm_night_window_end(dm_db* db, int64_t now);
void dm_cfg_defaults(dm_cfg* c);

// #endregion

// #region leases (tables sources, items, jobs, shards; rows are addressed by rowid)

typedef struct dm_counts {
	int64_t pending, running, done, failed, discarded;
} dm_counts;

// moves one row from `from` to running; extra is an optional AND clause, 1 and *id set on claim
int dm_lease_claim(
	dm_db* db, const char* table, const char* from, const char* extra, const char* owner, int ttl_s,
	int64_t* id
);
// the same with an ORDER BY clause over the table's columns in place of next_try, rowid
int dm_lease_claim_ordered(
	dm_db* db, const char* table, const char* from, const char* extra, const char* order_by,
	const char* owner, int ttl_s, int64_t* id
);
int dm_lease_renew(dm_db* db, const char* table, int64_t id, const char* owner, int ttl_s);
int dm_lease_done(dm_db* db, const char* table, int64_t id, const char* owner, const char* to);
// attempts+1, backoff 1 min doubling to 6 h, `failed` at max_attempts, else back to `from`
int dm_lease_fail(
	dm_db* db, const char* table, int64_t id, const char* owner, const char* from,
	const char* error, int max_attempts
);
// `discarded` with the reason kept in error; no retry
int dm_lease_discard(
	dm_db* db, const char* table, int64_t id, const char* owner, const char* error
);
// back to `from` without counting an attempt, retry after delay_s
int dm_lease_release(dm_db* db, const char* table, int64_t id, const char* from, int delay_s);
// running rows with an expired lease (all = every running row) go back to `from`; returns count
int dm_lease_recover(dm_db* db, const char* table, const char* from, int all);
int64_t dm_backoff_s(int attempts);

int dm_job_enqueue(dm_db* db, const char* stage, int64_t ref); // idempotent
int dm_stage_counts(dm_db* db, const char* stage, dm_counts* c);
const char* dm_stage_table(const char* stage); // "sources", "items", "shards" or "jobs"

// #endregion

// #region families

// LSH (16 bands of 4), near_dup_of at J >= 0.9, family at J >= 0.5 or shared lineage;
// minhash must already be stored in binaries.minhash. Returns the family id (>0) or <0.
int dm_family_assign(dm_db* db, int64_t binary_id, const char* lineage_key, dm_error* err);
int dm_split_of_sha(const char* sha_hex); // 0 train, 1 validation, 2 test

// #endregion

#endif
