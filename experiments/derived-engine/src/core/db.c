#include "db.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

// #region schema

static const char* const migrations[DM_DB_VERSION] = {
	// 1: the tables of the spec
	"CREATE TABLE meta(k TEXT PRIMARY KEY, v TEXT);"
	"CREATE TABLE runs(id INTEGER PRIMARY KEY, label TEXT, started INTEGER,"
	" archived INTEGER DEFAULT 0, corpus_sha TEXT);"
	"CREATE TABLE control(k TEXT PRIMARY KEY, v TEXT, updated INTEGER);"
	"CREATE TABLE corpora(sha256 TEXT PRIMARY KEY, id TEXT, yaml BLOB, added INTEGER);"
	"CREATE TABLE sources(id TEXT PRIMARY KEY, run INTEGER, corpus_sha TEXT, kind TEXT,"
	" domain TEXT, tier INTEGER, expect INTEGER, status TEXT DEFAULT 'pending',"
	" resolved_items INTEGER DEFAULT 0, error TEXT, spec TEXT, disabled INTEGER DEFAULT 0,"
	" grp TEXT DEFAULT '', max_bytes INTEGER DEFAULT 536870912, attempts INTEGER DEFAULT 0, "
	"next_try INTEGER DEFAULT 0,"
	" lease_owner TEXT, lease_until INTEGER, updated INTEGER);"
	"CREATE TABLE items(id INTEGER PRIMARY KEY, source TEXT, url TEXT UNIQUE, expect_size INTEGER,"
	" lineage_key TEXT, hint TEXT, status TEXT DEFAULT 'pending', attempts INTEGER DEFAULT 0,"
	" next_try INTEGER DEFAULT 0, lease_owner TEXT, lease_until INTEGER, bytes INTEGER,"
	" artifact_sha TEXT, error TEXT, artifact_path TEXT);"
	"CREATE INDEX items_claim ON items(status, next_try);"
	"CREATE TABLE binaries(id INTEGER PRIMARY KEY, sha256 TEXT UNIQUE, size INTEGER,"
	" first_item INTEGER, domain TEXT, toolchain TEXT, runnable INTEGER, family INTEGER,"
	" near_dup_of INTEGER, split INTEGER, stage TEXT, status TEXT, attempts INTEGER DEFAULT 0,"
	" next_try INTEGER DEFAULT 0, lease_owner TEXT, lease_until INTEGER, error TEXT,"
	" minhash BLOB, pack INTEGER, pack_off INTEGER, pack_clen INTEGER, path TEXT,"
	" validation INTEGER DEFAULT 0, parse_ok INTEGER);"
	"CREATE INDEX binaries_family ON binaries(family);"
	"CREATE TABLE binary_sources(binary INTEGER, item INTEGER, PRIMARY KEY(binary, item));"
	"CREATE TABLE families(id INTEGER PRIMARY KEY, root_binary INTEGER, size INTEGER,"
	" split INTEGER, merged_into INTEGER);"
	"CREATE TABLE runs_dyn(id INTEGER PRIMARY KEY, binary INTEGER, input TEXT, run INTEGER,"
	" ingress INTEGER, exited INTEGER, exit_status INTEGER, determinism INTEGER,"
	" det_pages_differ INTEGER, nsnaps INTEGER, wall_s REAL, json TEXT);"
	"CREATE TABLE snapshots(id INTEGER PRIMARY KEY, binary INTEGER, run_dyn INTEGER,"
	" ladder INTEGER, fuel INTEGER, mem_limit INTEGER, parent INTEGER, path TEXT, status TEXT,"
	" pack INTEGER);"
	"CREATE TABLE snap_stats(snapshot INTEGER PRIMARY KEY, json TEXT);"
	"CREATE TABLE codegen(binary INTEGER PRIMARY KEY, json TEXT);"
	"CREATE TABLE shards(id INTEGER PRIMARY KEY, kind TEXT, path TEXT, status TEXT, rows INTEGER,"
	" bytes INTEGER, r2_key TEXT, md5 TEXT, run INTEGER, seq INTEGER, created INTEGER,"
	" idx_path TEXT, attempts INTEGER DEFAULT 0, next_try INTEGER DEFAULT 0, lease_owner TEXT,"
	" lease_until INTEGER, error TEXT);"
	"CREATE INDEX shards_claim ON shards(status, next_try);"
	"CREATE TABLE spool_files(path TEXT PRIMARY KEY, inode INTEGER, dev INTEGER, size INTEGER,"
	" uid INTEGER, created INTEGER, uploaded INTEGER DEFAULT 0, r2_key TEXT, md5 TEXT,"
	" reaped INTEGER DEFAULT 0, owner_kind TEXT, owner_id INTEGER);"
	"CREATE TABLE discovery(epoch INTEGER PRIMARY KEY, json TEXT);"
	"CREATE TABLE analysis_runs(id INTEGER PRIMARY KEY, at INTEGER, json TEXT);"
	"CREATE TABLE events(at INTEGER, level TEXT, msg TEXT);",
	// 2: queue and bookkeeping tables of the daemon
	"CREATE TABLE jobs(id INTEGER PRIMARY KEY, stage TEXT, ref INTEGER, status TEXT DEFAULT"
	" 'pending', attempts INTEGER DEFAULT 0, next_try INTEGER DEFAULT 0, lease_owner TEXT,"
	" lease_until INTEGER, error TEXT, updated INTEGER, UNIQUE(stage, ref));"
	"CREATE INDEX jobs_claim ON jobs(stage, status, next_try);"
	"CREATE TABLE lsh(band INTEGER, h INTEGER, binary INTEGER);"
	"CREATE INDEX lsh_band ON lsh(band, h);"
	"CREATE TABLE bstat(binary INTEGER PRIMARY KEY, init_pages INTEGER, zero_pages INTEGER,"
	" data_pages INTEGER, unique_pages INTEGER, data_bytes INTEGER, placed_bytes INTEGER,"
	" unplaced_bytes INTEGER, code_bytes INTEGER, wasi TEXT, executable INTEGER);"
	"CREATE TABLE quota(bucket TEXT PRIMARY KEY, n INTEGER);",
	// 3: snapshot-level validation flag, registered extraction directories, the sample reservoir
	"ALTER TABLE snapshots ADD COLUMN validation INTEGER DEFAULT 0;"
	"CREATE TABLE spool_dirs(path TEXT PRIMARY KEY, owner_kind TEXT, owner_id INTEGER, created "
	"INTEGER,"
	" removed INTEGER DEFAULT 0);"
	"CREATE TABLE sample_pool(slot INTEGER PRIMARY KEY, family INTEGER, prio INTEGER);"
	"CREATE INDEX sample_pool_fam ON sample_pool(family, prio);"
	"CREATE UNIQUE INDEX sample_pool_prio ON sample_pool(prio);",
	// 4: families whose priced members disagree on split, indexes for the price claim and the split
	// freeze
	"ALTER TABLE families ADD COLUMN mixed INTEGER DEFAULT 0;"
	"CREATE INDEX snapshots_binary ON snapshots(binary);"
	"CREATE INDEX snapshots_parent ON snapshots(parent);",
	// 5: what a dyn run observed (workload quality), the quality level per binary, epoch
	// checkpoints
	"ALTER TABLE runs_dyn ADD COLUMN stdout_bytes INTEGER DEFAULT 0;"
	"ALTER TABLE runs_dyn ADD COLUMN stderr_bytes INTEGER DEFAULT 0;"
	"ALTER TABLE runs_dyn ADD COLUMN fuel_lo INTEGER DEFAULT 0;"
	"ALTER TABLE runs_dyn ADD COLUMN fuel_hi INTEGER DEFAULT 0;"
	"ALTER TABLE runs_dyn ADD COLUMN pages_changed INTEGER DEFAULT -1;"
	"ALTER TABLE runs_dyn ADD COLUMN env_mask INTEGER DEFAULT -1;"
	"ALTER TABLE runs_dyn ADD COLUMN q INTEGER DEFAULT 0;"
	"ALTER TABLE binaries ADD COLUMN q INTEGER DEFAULT 0;"
	"CREATE INDEX runs_dyn_binary ON runs_dyn(binary);"
	"CREATE TABLE checkpoints(run INTEGER, hours INTEGER, at INTEGER, uptime_s INTEGER, elapsed_s "
	"REAL,"
	" val_saved INTEGER, path TEXT, PRIMARY KEY(run, hours));",
	// 6: the cover pass looked up binary_sources by item with a full scan per spool row and held
	// the
	// write lock for minutes once the corpus grew; it also walked every reaped spool row
	"CREATE INDEX binary_sources_item ON binary_sources(item);"
	"CREATE INDEX spool_files_open ON spool_files(owner_kind, owner_id) WHERE uploaded=0 AND "
	"reaped=0;",
	// 7: where a snapshot's frame sits in its pack, so price can restore a reaped coredump
	"ALTER TABLE snapshots ADD COLUMN pack_off INTEGER;"
	"ALTER TABLE snapshots ADD COLUMN pack_clen INTEGER;",
	// 8: refusals per path; reap took the oldest 5,000 candidates in a fixed order, so 5,000 it
	// could
	// never unlink (a recursive chown made their directories unreadable) stopped every pass for
	// good
	"ALTER TABLE spool_files ADD COLUMN refused INTEGER DEFAULT 0;"
	"ALTER TABLE spool_dirs ADD COLUMN refused INTEGER DEFAULT 0;",
	// 9: workload adapters
	"CREATE TABLE adapters(id TEXT PRIMARY KEY, json TEXT, prio REAL DEFAULT 0, updated INTEGER);"
	"CREATE TABLE adapt_jobs(id INTEGER PRIMARY KEY, adapter TEXT, size TEXT, profile INTEGER "
	"DEFAULT 0,"
	" UNIQUE(adapter, size, profile));"
	"CREATE TABLE workloads(id INTEGER PRIMARY KEY, adapter TEXT, size TEXT, profile INTEGER, "
	"run_dyn INTEGER,"
	" binary INTEGER, wfamily TEXT, domain TEXT, provenance TEXT, host TEXT, ok INTEGER, q INTEGER,"
	" boundaries INTEGER, pages_changed INTEGER, metrics TEXT, at INTEGER);"
	"CREATE INDEX workloads_family ON workloads(wfamily);"
	"ALTER TABLE runs_dyn ADD COLUMN sem INTEGER DEFAULT 0;",
	// 10: manifest v2: engine-verified checks, mutation metrics and identities
	"ALTER TABLE workloads ADD COLUMN verified INTEGER DEFAULT 0;"
	"ALTER TABLE workloads ADD COLUMN verify_note TEXT;"
	"ALTER TABLE workloads ADD COLUMN max_changed INTEGER DEFAULT 0;"
	"ALTER TABLE workloads ADD COLUMN peak_pages INTEGER DEFAULT 0;"
	"ALTER TABLE workloads ADD COLUMN identity TEXT;",
	// 11: hydrate stage: one row per adapter that declares "hydrate": true
	"CREATE TABLE hydrate(id INTEGER PRIMARY KEY, adapter TEXT UNIQUE, status TEXT DEFAULT "
	"'pending',"
	" step TEXT, error TEXT, seconds REAL, bytes INTEGER, at INTEGER);",
};

// #endregion

// #region connection

static int exec_plain(sqlite3* h, const char* sql) {
	return sqlite3_exec(h, sql, NULL, NULL, NULL);
}

static int user_version(sqlite3* h) {
	sqlite3_stmt* st;
	int v = 0;
	if (sqlite3_prepare_v2(h, "PRAGMA user_version", -1, &st, NULL) == SQLITE_OK) {
		if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int(st, 0);
		sqlite3_finalize(st);
	}
	return v;
}

static int migrate(sqlite3* h, dm_error* err) {
	if (user_version(h) >= DM_DB_VERSION) return DM_OK;
	if (exec_plain(h, "BEGIN IMMEDIATE") != SQLITE_OK)
		return dm_err_set(err, DM_EIO, "migrate: %s", sqlite3_errmsg(h));
	int v = user_version(h);
	for (; v < DM_DB_VERSION; v++) {
		char* msg = NULL;
		if (sqlite3_exec(h, migrations[v], NULL, NULL, &msg) != SQLITE_OK) {
			int rc = dm_err_set(err, DM_EIO, "migration %d: %s", v + 1, msg ? msg : "?");
			sqlite3_free(msg);
			exec_plain(h, "ROLLBACK");
			return rc;
		}
	}
	char pragma[48];
	snprintf(pragma, sizeof pragma, "PRAGMA user_version=%d", DM_DB_VERSION);
	exec_plain(h, pragma);
	exec_plain(h, "COMMIT");
	return DM_OK;
}

int dm_db_open(const char* path, dm_db** out, dm_error* err) {
	char dir[600];
	snprintf(dir, sizeof dir, "%s", path);
	char* slash = strrchr(dir, '/');
	if (slash && slash != dir) {
		*slash = 0;
		if (dm_mkdir_p(dir, err)) return err ? err->code : DM_EIO;
	}
	dm_db* db = calloc(1, sizeof *db);
	if (!db) return dm_err_set(err, DM_ENOMEM, "out of memory");
	int rc = sqlite3_open_v2(
		path, &db->h, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, NULL
	);
	if (rc != SQLITE_OK) {
		dm_err_set(err, DM_EIO, "open %s: %s", path, db->h ? sqlite3_errmsg(db->h) : "?");
		sqlite3_close(db->h);
		free(db);
		return DM_EIO;
	}
	sqlite3_busy_timeout(db->h, 5000);
	exec_plain(db->h, "PRAGMA journal_mode=WAL");
	exec_plain(db->h, "PRAGMA synchronous=NORMAL");
	exec_plain(db->h, "PRAGMA temp_store=MEMORY");
	if (migrate(db->h, err)) {
		sqlite3_close(db->h);
		free(db);
		return DM_EIO;
	}
	*out = db;
	return DM_OK;
}

void dm_db_close(dm_db* db) {
	if (!db) return;
	sqlite3_close(db->h);
	free(db);
}

int dm_db_version(dm_db* db) {
	return user_version(db->h);
}

// #endregion

// #region statements

static int vbind(sqlite3_stmt* st, const char* fmt, va_list ap) {
	int i = 1;
	for (const char* f = fmt; f && *f; f++, i++) {
		int rc = SQLITE_OK;
		switch (*f) {
			case 'i': rc = sqlite3_bind_int(st, i, va_arg(ap, int)); break;
			case 'l': rc = sqlite3_bind_int64(st, i, va_arg(ap, int64_t)); break;
			case 'd': rc = sqlite3_bind_double(st, i, va_arg(ap, double)); break;
			case 's': {
				const char* s = va_arg(ap, const char*);
				rc = s ? sqlite3_bind_text(st, i, s, -1, SQLITE_TRANSIENT)
					   : sqlite3_bind_null(st, i);
				break;
			}
			case 'n': rc = sqlite3_bind_null(st, i); break;
			case 'b': {
				const void* p = va_arg(ap, const void*);
				size_t n = va_arg(ap, size_t);
				rc = sqlite3_bind_blob64(st, i, p, n, SQLITE_TRANSIENT);
				break;
			}
			default: return SQLITE_MISUSE;
		}
		if (rc != SQLITE_OK) return rc;
	}
	return SQLITE_OK;
}

static int vscan(dm_db* db, const char* sql, const char* fmt, dm_row_cb cb, void* u, va_list ap) {
	sqlite3_stmt* st;
	if (sqlite3_prepare_v2(db->h, sql, -1, &st, NULL) != SQLITE_OK) return DM_EIO;
	if (vbind(st, fmt, ap) != SQLITE_OK) {
		sqlite3_finalize(st);
		return DM_EIO;
	}
	int rc, out = DM_OK;
	while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
		if (cb && cb(u, st)) break;
	}
	if (rc != SQLITE_ROW && rc != SQLITE_DONE) out = DM_EIO;
	sqlite3_finalize(st);
	return out;
}

int dm_db_run(dm_db* db, const char* sql, const char* fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	int rc = vscan(db, sql, fmt, NULL, NULL, ap);
	va_end(ap);
	return rc;
}

int dm_db_each(dm_db* db, const char* sql, const char* fmt, dm_row_cb cb, void* u, ...) {
	va_list ap;
	va_start(ap, u);
	int rc = vscan(db, sql, fmt, cb, u, ap);
	va_end(ap);
	return rc;
}

int64_t dm_db_changes(dm_db* db) {
	return sqlite3_changes64(db->h);
}

int64_t dm_db_last_id(dm_db* db) {
	return sqlite3_last_insert_rowid(db->h);
}

typedef struct {
	int64_t v;
	int found;
	char* s;
	size_t n;
} one;

static int one_i64(void* u, sqlite3_stmt* st) {
	one* o = u;
	if (sqlite3_column_type(st, 0) != SQLITE_NULL) {
		o->v = sqlite3_column_int64(st, 0);
		o->found = 1;
	}
	return 1;
}

static int one_str(void* u, sqlite3_stmt* st) {
	one* o = u;
	const unsigned char* t = sqlite3_column_text(st, 0);
	if (t) {
		snprintf(o->s, o->n, "%s", (const char*) t);
		o->found = 1;
	}
	return 1;
}

int64_t dm_db_i64(dm_db* db, int64_t dflt, const char* sql, const char* fmt, ...) {
	one o = {dflt, 0, NULL, 0};
	va_list ap;
	va_start(ap, fmt);
	vscan(db, sql, fmt, one_i64, &o, ap);
	va_end(ap);
	return o.found ? o.v : dflt;
}

int dm_db_str(dm_db* db, char* out, size_t n, const char* sql, const char* fmt, ...) {
	one o = {0, 0, out, n};
	if (n) out[0] = 0;
	va_list ap;
	va_start(ap, fmt);
	vscan(db, sql, fmt, one_str, &o, ap);
	va_end(ap);
	return o.found ? 0 : 1;
}

int dm_db_begin(dm_db* db) {
	return exec_plain(db->h, "BEGIN IMMEDIATE") == SQLITE_OK ? DM_OK : DM_EIO;
}

int dm_db_commit(dm_db* db) {
	return exec_plain(db->h, "COMMIT") == SQLITE_OK ? DM_OK : DM_EIO;
}

void dm_db_rollback(dm_db* db) {
	exec_plain(db->h, "ROLLBACK");
}

void dm_db_event(dm_db* db, const char* level, const char* fmt, ...) {
	char msg[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof msg, fmt, ap);
	va_end(ap);
	dm_db_run(db, "INSERT INTO events(at, level, msg) VALUES(?,?,?)", "lss", dm_now(), level, msg);
}

// #endregion

// #region control and settings

int dm_ctl_get(dm_db* db, const char* k, char* out, size_t n) {
	return dm_db_str(db, out, n, "SELECT v FROM control WHERE k=?", "s", k);
}

int dm_ctl_put(dm_db* db, const char* k, const char* v) {
	return dm_db_run(
		db,
		"INSERT INTO control(k, v, updated) VALUES(?1, ?2, ?3)"
		" ON CONFLICT(k) DO UPDATE SET v=?2, updated=?3",
		"ssl", k, v, dm_now()
	);
}

int dm_ctl_del(dm_db* db, const char* k) {
	return dm_db_run(db, "DELETE FROM control WHERE k=?", "s", k);
}

int64_t dm_ctl_i64(dm_db* db, const char* k, int64_t dflt) {
	char b[64];
	if (dm_ctl_get(db, k, b, sizeof b)) return dflt;
	return strtoll(b, NULL, 10);
}

// test builds keep the night profile off so no suite depends on the wall clock; the night tests
// turn it on
#ifdef DM_TEST
	#define NIGHT_DEFAULT "off"
#else
	#define NIGHT_DEFAULT "on"
#endif

static const dm_setting settings[] = {
	{"cpu_slots", "8", DM_SET_INT, 1, 64, NULL},
	{"fetch_parallel", "3", DM_SET_INT, 1, 16, NULL},
	{"net_rate", "4M", DM_SET_SIZE, 1024, 1LL << 40, NULL},
	{"dyn_parallel", "2", DM_SET_INT, 0, 16, NULL},
	{"adapt_parallel", "1", DM_SET_INT, 0, 8, NULL},
	{"upload_parallel", "4", DM_SET_INT, 1, 32, NULL},
	{"m13_parallel", "1", DM_SET_INT, 1, 32, NULL},
	{"starve_ms", "60000", DM_SET_INT, 0, 86400000, NULL},
	{"mem_cap", "7G", DM_SET_SIZE, 64LL << 20, 1LL << 40, NULL},
	{"spool_cap", "60G", DM_SET_SIZE, 1LL << 20, 1LL << 50, NULL},
	{"min_free_root", "300G", DM_SET_SIZE, 0, 1LL << 50, NULL},
	{"min_free_sys", "30G", DM_SET_SIZE, 0, 1LL << 50, NULL},
	{"min_free_mem", "4G", DM_SET_SIZE, 0, 1LL << 50, NULL},
	{"pack_level", "15", DM_SET_INT, 1, 19, NULL},
	{"pack_target", "512M", DM_SET_SIZE, 1LL << 20, 4LL << 30, NULL},
	{"pack_age", "3600", DM_SET_INT, 1, 86400, NULL},
	{"codegen_quota", "6000", DM_SET_INT, 0, 1000000, NULL},
	{"analysis_every", "7200", DM_SET_INT, 60, 604800, NULL},
	{"sample_threshold", "2048", DM_SET_INT, 0, 4100, NULL},
	{"sample_cap", "600000", DM_SET_INT, 0, 100000000, NULL},
	{"gpu", "on", DM_SET_ONOFF, 0, 0, NULL},
	{"lab", "on", DM_SET_ONOFF, 0, 0, NULL},
	{"disc_share_residual", "50", DM_SET_INT, 0, 100, NULL},
	{"disc_share_access", "30", DM_SET_INT, 0, 100, NULL},
	{"disc_share_mutation", "20", DM_SET_INT, 0, 100, NULL},
	{"stages", "all", DM_SET_LIST, 0, 0,
	 "all,resolve,fetch,extract,static,store,codegen,hydrate,adapt,dyn,profile,price,m13,alloc,"
	 "upload"},
	{"reap_mode", "dry", DM_SET_ENUM, 0, 0, "off,dry,on"},
	{"max_attempts", "5", DM_SET_INT, 1, 100, NULL},
	{"dyn_inputs", "noargs,help,version,stdin-text,stdin-bin", DM_SET_LIST, 0, 0,
	 "noargs,help,version,stdin-text,stdin-bin"},
	{"family_cap", "40", DM_SET_INT, 1, 100000, NULL},
	{"tier_max", "1", DM_SET_INT, 1, 3, NULL},
	// the night profile: between night_window's ends (local time in night_tz, read at startup) the
	// night_profile overrides apply; `derived night skip` keeps the day profile for one window
	{"night", NIGHT_DEFAULT, DM_SET_ONOFF, 0, 0, NULL},
	{"night_window", "23:00-07:00", DM_SET_WINDOW, 0, 0, NULL},
	{"night_tz", "America/Chicago", DM_SET_TZ, 0, 0, NULL},
	{"night_profile", "cpu_slots=12,fetch_parallel=8,dyn_parallel=6,net_rate=12M", DM_SET_PROFILE,
	 0, 0, "cpu_slots,fetch_parallel,dyn_parallel,upload_parallel,net_rate,net_trip,load_cap,gpu"},
	// CPU and GPU work pause at this Tctl (C) and resume 10 C lower; 0 turns the trip off
	{"temp_trip", "96", DM_SET_INT, 0, 105, NULL},
	// source ids whose items fetch claims first ("none" for plain queue order)
	{"fetch_first", "wasmer,vmware-wasi-runtimes,emscripten-forge", DM_SET_IDS, 0, 0, NULL},
	{"shard_target", "64M", DM_SET_SIZE, 1LL << 16, 2LL << 30, NULL},
	{"shard_age", "300", DM_SET_INT, 1, 86400, NULL},
	{"load_cap", "16", DM_SET_INT, 1, 1024, NULL},
	{"net_trip", "3M", DM_SET_SIZE, 1024, 1LL << 40, NULL},
	{"gpu_other_cap", "2G", DM_SET_SIZE, 0, 1LL << 40, NULL},
	{"q2_fuel", "16777216", DM_SET_INT, 1, 1LL << 62, NULL},
	{"q3_fuel", "67108864", DM_SET_INT, 1, 1LL << 62, NULL},
	{"q2_pages", "16", DM_SET_INT, 0, 1LL << 32, NULL},
	{"q3_pages", "256", DM_SET_INT, 0, 1LL << 32, NULL},
};

const dm_setting* dm_settings(size_t* n) {
	*n = sizeof settings / sizeof settings[0];
	return settings;
}

static const dm_setting* find_setting(const char* key) {
	for (size_t i = 0; i < sizeof settings / sizeof settings[0]; i++)
		if (strcmp(settings[i].key, key) == 0) return &settings[i];
	return NULL;
}

static int in_choices(const char* choices, const char* tok, size_t len) {
	const char* p = choices;
	while (*p) {
		const char* e = strchr(p, ',');
		size_t l = e ? (size_t) (e - p) : strlen(p);
		if (l == len && strncmp(p, tok, len) == 0) return 1;
		p += l + (e ? 1 : 0);
	}
	return 0;
}

static int window_parse(const char* w, int* start, int* end) {
	int h1, m1, h2, m2;
	char tail;
	if (!w || sscanf(w, "%2d:%2d-%2d:%2d%c", &h1, &m1, &h2, &m2, &tail) != 4) return -1;
	if (h1 < 0 || h1 > 23 || h2 < 0 || h2 > 23 || m1 < 0 || m1 > 59 || m2 < 0 || m2 > 59) return -1;
	*start = h1 * 60 + m1;
	*end = h2 * 60 + m2;
	return *start == *end ? -1 : 0;
}

static int set_check(const dm_setting* s, const char* key, const char* val, dm_error* err);

static int profile_check(const dm_setting* s, const char* val, dm_error* err) {
	char buf[512];
	snprintf(buf, sizeof buf, "%s", val);
	for (char *save = NULL, *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
		char* eq = strchr(t, '=');
		if (!eq || eq == t || !eq[1])
			return dm_err_set(err, DM_EINVAL, "%s: expected key=value pairs", s->key);
		*eq = 0;
		if (!in_choices(s->choices, t, strlen(t)))
			return dm_err_set(
				err, DM_EINVAL, "%s: %s cannot change at night (allowed: %s)", s->key, t, s->choices
			);
		int rc = set_check(find_setting(t), t, eq + 1, err);
		if (rc) return rc;
	}
	return DM_OK;
}

static int set_check(const dm_setting* s, const char* key, const char* val, dm_error* err) {
	if (!s) return dm_err_set(err, DM_EINVAL, "unknown setting %s", key);
	if (!val || !*val) return dm_err_set(err, DM_EINVAL, "%s: empty value", key);
	switch (s->kind) {
		case DM_SET_INT:
		case DM_SET_SIZE: {
			int64_t v;
			if (s->kind == DM_SET_SIZE)
				v = dm_parse_size(val);
			else {
				char* end;
				errno = 0;
				v = strtoll(val, &end, 10);
				if (*end || errno) v = -1;
			}
			if (v < s->lo || v > s->hi)
				return dm_err_set(err, DM_EINVAL, "%s: %s is out of range", key, val);
			break;
		}
		case DM_SET_ONOFF:
			if (strcmp(val, "on") && strcmp(val, "off"))
				return dm_err_set(err, DM_EINVAL, "%s: expected on or off", key);
			break;
		case DM_SET_ENUM:
			if (!in_choices(s->choices, val, strlen(val)))
				return dm_err_set(err, DM_EINVAL, "%s: expected one of %s", key, s->choices);
			break;
		case DM_SET_LIST: {
			const char* p = val;
			while (*p) {
				const char* e = strchr(p, ',');
				size_t l = e ? (size_t) (e - p) : strlen(p);
				if (!l || !in_choices(s->choices, p, l))
					return dm_err_set(
						err, DM_EINVAL, "%s: bad member in %s (allowed: %s)", key, val, s->choices
					);
				p += l + (e ? 1 : 0);
			}
			break;
		}
		case DM_SET_IDS:
			// the members go into SQL as quoted literals, so only id characters pass
			for (const char* p = val; *p; p++)
				if (!(isalnum((unsigned char) *p) || strchr("._-,", *p)) ||
					(*p == ',' && (p == val || !p[1] || p[1] == ',')))
					return dm_err_set(
						err, DM_EINVAL, "%s: expected comma-separated source ids", key
					);
			break;
		case DM_SET_WINDOW: {
			int a, b;
			if (window_parse(val, &a, &b))
				return dm_err_set(err, DM_EINVAL, "%s: expected HH:MM-HH:MM", key);
			break;
		}
		case DM_SET_TZ: {
			char zp[300];
			struct stat zs;
			for (const char* p = val; *p; p++)
				if (!(isalnum((unsigned char) *p) || strchr("_+-/", *p)))
					return dm_err_set(err, DM_EINVAL, "%s: bad zone", key);
			snprintf(zp, sizeof zp, "/usr/share/zoneinfo/%s", val);
			if (strstr(val, "..") || val[0] == '/' || stat(zp, &zs) != 0 || !S_ISREG(zs.st_mode))
				return dm_err_set(
					err, DM_EINVAL, "%s: %s is not a zone in /usr/share/zoneinfo", key, val
				);
			break;
		}
		case DM_SET_PROFILE: return profile_check(s, val, err);
	}
	return DM_OK;
}

int dm_set_put(dm_db* db, const char* key, const char* val, dm_error* err) {
	const dm_setting* s = find_setting(key);
	int rc = set_check(s, key, val, err);
	if (rc) return rc;
	if (dm_ctl_put(db, key, val)) return dm_err_set(err, DM_EIO, "db write failed");
	return DM_OK;
}

int dm_set_get(dm_db* db, const char* key, char* out, size_t n) {
	const dm_setting* s = find_setting(key);
	if (!s) return -1;
	if (dm_ctl_get(db, key, out, n)) snprintf(out, n, "%s", s->def);
	return 0;
}

static int64_t cfg_num(dm_db* db, const char* key) {
	char b[256];
	dm_set_get(db, key, b, sizeof b);
	const dm_setting* s = find_setting(key);
	int64_t v = s->kind == DM_SET_SIZE ? dm_parse_size(b) : strtoll(b, NULL, 10);
	if (v < 0) {
		v = s->kind == DM_SET_SIZE ? dm_parse_size(s->def) : strtoll(s->def, NULL, 10);
	}
	return v;
}

void dm_cfg_defaults(dm_cfg* c) {
	memset(c, 0, sizeof *c);
	c->cpu_slots = 8, c->fetch_parallel = 3, c->dyn_parallel = 2, c->pack_level = 15,
	c->adapt_parallel = 1;
	c->upload_parallel = 4, c->m13_parallel = 1, c->starve_ms = 60000;
	c->codegen_quota = 6000, c->analysis_every = 7200, c->sample_threshold = 2048;
	c->max_attempts = 5, c->family_cap = 40, c->pack_age = 3600, c->shard_age = 300;
	c->load_cap = 16, c->net_rate = 4LL << 20, c->mem_cap = 7LL << 30;
	c->spool_cap = 60LL << 30, c->min_free_root = 300LL << 30, c->min_free_sys = 30LL << 30;
	c->min_free_mem = 4LL << 30;
	c->pack_target = 512LL << 20, c->sample_cap = 600000, c->shard_target = 64LL << 20;
	c->net_trip = 3LL << 20, c->gpu_other_cap = 2LL << 30, c->gpu = 1, c->lab = 1,
	c->temp_trip = 96;
	snprintf(c->stages, sizeof c->stages, "all");
	snprintf(c->reap_mode, sizeof c->reap_mode, "dry");
	snprintf(c->dyn_inputs, sizeof c->dyn_inputs, "noargs,help,version,stdin-text,stdin-bin");
}

// #region night profile

static int tz_done;

void dm_tz_init(dm_db* db) {
	char tz[128];
	dm_set_get(db, "night_tz", tz, sizeof tz);
	setenv("TZ", tz, 1);
	tzset();
	tz_done = 1;
}

static int night_in_window(const char* w, int64_t t) {
	int a, b;
	if (window_parse(w, &a, &b)) return 0;
	time_t tt = (time_t) t;
	struct tm tm;
	localtime_r(&tt, &tm);
	int m = tm.tm_hour * 60 + tm.tm_min;
	return a < b ? m >= a && m < b : m >= a || m < b;
}

static int night_at(const char* w, int64_t skip_until, int64_t t) {
	return t >= skip_until && night_in_window(w, t);
}

int dm_night_state(dm_db* db, int64_t now, int64_t* until) {
	char on[8], w[32];
	dm_set_get(db, "night", on, sizeof on);
	dm_set_get(db, "night_window", w, sizeof w);
	if (until) *until = 0;
	if (strcmp(on, "on") != 0) return 0;
	// a process that never set TZ would read the window in the system zone (UTC on paisley)
	if (!tz_done) dm_tz_init(db);
	int64_t skip = dm_ctl_i64(db, "night_skip_until", 0);
	int act = night_at(w, skip, now);
	// minute steps follow DST without date arithmetic; two days always holds a change
	for (int64_t t = now - now % 60 + 60; until && t < now + 2 * 86400 + 120; t += 60)
		if (night_at(w, skip, t) != act) {
			*until = t;
			break;
		}
	return act;
}

int64_t dm_night_window_end(dm_db* db, int64_t now) {
	char w[32];
	dm_set_get(db, "night_window", w, sizeof w);
	int64_t t = now - now % 60;
	int64_t lim = now + 2 * 86400 + 120;
	while (t < lim && !night_in_window(w, t)) t += 60;
	while (t < lim && night_in_window(w, t)) t += 60;
	return t;
}

// values were checked when set; anything that no longer parses is left at the day value
static void night_apply(dm_db* db, dm_cfg* c) {
	char p[512];
	dm_set_get(db, "night_profile", p, sizeof p);
	for (char *save = NULL, *t = strtok_r(p, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
		char* v = strchr(t, '=');
		if (!v) continue;
		*v++ = 0;
		dm_error e;
		if (set_check(find_setting(t), t, v, &e)) continue;
		if (!strcmp(t, "cpu_slots"))
			c->cpu_slots = atoi(v);
		else if (!strcmp(t, "fetch_parallel"))
			c->fetch_parallel = atoi(v);
		else if (!strcmp(t, "dyn_parallel"))
			c->dyn_parallel = atoi(v);
		else if (!strcmp(t, "upload_parallel"))
			c->upload_parallel = atoi(v);
		else if (!strcmp(t, "load_cap"))
			c->load_cap = atoi(v);
		else if (!strcmp(t, "net_rate"))
			c->net_rate = dm_parse_size(v);
		else if (!strcmp(t, "net_trip"))
			c->net_trip = dm_parse_size(v);
		else if (!strcmp(t, "gpu"))
			c->gpu = strcmp(v, "off") != 0;
	}
}

// #endregion

int dm_cfg_load(dm_db* db, dm_cfg* c) {
	return dm_cfg_load_at(db, c, dm_now());
}

int dm_cfg_load_at(dm_db* db, dm_cfg* c, int64_t now) {
	char b[256];
	dm_cfg_defaults(c);
	c->cpu_slots = (int) cfg_num(db, "cpu_slots");
	c->fetch_parallel = (int) cfg_num(db, "fetch_parallel");
	c->dyn_parallel = (int) cfg_num(db, "dyn_parallel");
	c->adapt_parallel = (int) cfg_num(db, "adapt_parallel");
	c->upload_parallel = (int) cfg_num(db, "upload_parallel");
	c->m13_parallel = (int) cfg_num(db, "m13_parallel");
	c->starve_ms = (int) cfg_num(db, "starve_ms");
	c->pack_level = (int) cfg_num(db, "pack_level");
	c->codegen_quota = (int) cfg_num(db, "codegen_quota");
	c->analysis_every = (int) cfg_num(db, "analysis_every");
	c->sample_threshold = (int) cfg_num(db, "sample_threshold");
	c->max_attempts = (int) cfg_num(db, "max_attempts");
	c->family_cap = (int) cfg_num(db, "family_cap");
	c->pack_age = (int) cfg_num(db, "pack_age");
	c->shard_age = (int) cfg_num(db, "shard_age");
	c->load_cap = (int) cfg_num(db, "load_cap");
	c->net_rate = cfg_num(db, "net_rate");
	c->mem_cap = cfg_num(db, "mem_cap");
	c->spool_cap = cfg_num(db, "spool_cap");
	c->min_free_root = cfg_num(db, "min_free_root");
	c->min_free_sys = cfg_num(db, "min_free_sys");
	c->min_free_mem = cfg_num(db, "min_free_mem");
	c->pack_target = cfg_num(db, "pack_target");
	c->sample_cap = cfg_num(db, "sample_cap");
	c->shard_target = cfg_num(db, "shard_target");
	c->net_trip = cfg_num(db, "net_trip");
	c->gpu_other_cap = cfg_num(db, "gpu_other_cap");
	dm_set_get(db, "gpu", b, sizeof b);
	c->gpu = strcmp(b, "off") != 0;
	dm_set_get(db, "lab", b, sizeof b);
	c->lab = strcmp(b, "off") != 0;
	dm_set_get(db, "stages", c->stages, sizeof c->stages);
	dm_set_get(db, "reap_mode", c->reap_mode, sizeof c->reap_mode);
	dm_set_get(db, "dyn_inputs", c->dyn_inputs, sizeof c->dyn_inputs);
	c->temp_trip = (int) cfg_num(db, "temp_trip");
	c->night = dm_night_state(db, now, NULL);
	if (c->night) night_apply(db, c);
	return DM_OK;
}

// #endregion

// #region leases

int64_t dm_backoff_s(int attempts) {
	if (attempts < 1) attempts = 1;
	if (attempts > 10) attempts = 10;
	int64_t s = 60LL << (attempts - 1);
	return s > 21600 ? 21600 : s;
}

int dm_lease_claim(
	dm_db* db, const char* table, const char* from, const char* extra, const char* owner, int ttl_s,
	int64_t* id
) {
	return dm_lease_claim_ordered(db, table, from, extra, "next_try, rowid", owner, ttl_s, id);
}

int dm_lease_claim_ordered(
	dm_db* db, const char* table, const char* from, const char* extra, const char* order_by,
	const char* owner, int ttl_s, int64_t* id
) {
	char sql[1536];
	int w = snprintf(
		sql, sizeof sql,
		"UPDATE %s SET status='running', lease_owner=?1, lease_until=?2 WHERE rowid=("
		"SELECT rowid FROM %s WHERE status=?3 AND next_try<=?4%s%s ORDER BY %s LIMIT 1)"
		" AND status=?3 RETURNING rowid",
		table, table, extra && *extra ? " AND " : "", extra && *extra ? extra : "", order_by
	);
	if (w < 0 || (size_t) w >= sizeof sql) return DM_EINVAL;
	int64_t now = dm_now();
	one o = {0, 0, NULL, 0};
	sqlite3_stmt* st;
	if (sqlite3_prepare_v2(db->h, sql, -1, &st, NULL) != SQLITE_OK) return DM_EIO;
	sqlite3_bind_text(st, 1, owner, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int64(st, 2, now + ttl_s);
	sqlite3_bind_text(st, 3, from, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int64(st, 4, now);
	int rc = sqlite3_step(st);
	if (rc == SQLITE_ROW) {
		o.v = sqlite3_column_int64(st, 0);
		o.found = 1;
	}
	// finalise only after reading the row; RETURNING runs the update on first step
	while (sqlite3_step(st) == SQLITE_ROW) {
	}
	sqlite3_finalize(st);
	if (rc != SQLITE_ROW && rc != SQLITE_DONE) return DM_EIO;
	if (o.found) *id = o.v;
	return o.found;
}

int dm_lease_renew(dm_db* db, const char* table, int64_t id, const char* owner, int ttl_s) {
	char sql[256];
	snprintf(
		sql, sizeof sql,
		"UPDATE %s SET lease_until=?1 WHERE rowid=?2 AND lease_owner=?3 AND status='running'", table
	);
	dm_db_run(db, sql, "lls", dm_now() + ttl_s, id, owner);
	return dm_db_changes(db) == 1;
}

int dm_lease_done(dm_db* db, const char* table, int64_t id, const char* owner, const char* to) {
	char sql[256];
	snprintf(
		sql, sizeof sql,
		"UPDATE %s SET status=?1, lease_owner=NULL, lease_until=NULL, error=NULL"
		" WHERE rowid=?2 AND lease_owner=?3",
		table
	);
	dm_db_run(db, sql, "sls", to, id, owner);
	return dm_db_changes(db) == 1;
}

int dm_lease_fail(
	dm_db* db, const char* table, int64_t id, const char* owner, const char* from,
	const char* error, int max_attempts
) {
	char sql[512];
	snprintf(
		sql, sizeof sql,
		"UPDATE %s SET attempts=attempts+1, error=?1, lease_owner=NULL, lease_until=NULL,"
		" status=CASE WHEN attempts+1>=?2 THEN 'failed' ELSE ?3 END,"
		" next_try=?4+MIN(21600, 60*(1<<MIN(attempts,10)))"
		" WHERE rowid=?5 AND lease_owner=?6",
		table
	);
	dm_db_run(
		db, sql,
		"sisll"
		"s",
		error, max_attempts, from, dm_now(), id, owner
	);
	return dm_db_changes(db) == 1;
}

int dm_lease_discard(
	dm_db* db, const char* table, int64_t id, const char* owner, const char* error
) {
	char sql[256];
	snprintf(
		sql, sizeof sql,
		"UPDATE %s SET status='discarded', error=?1, lease_owner=NULL, lease_until=NULL"
		" WHERE rowid=?2 AND lease_owner=?3",
		table
	);
	dm_db_run(db, sql, "sls", error, id, owner);
	return dm_db_changes(db) == 1;
}

int dm_lease_release(dm_db* db, const char* table, int64_t id, const char* from, int delay_s) {
	char sql[256];
	snprintf(
		sql, sizeof sql,
		"UPDATE %s SET status=?1, lease_owner=NULL, lease_until=NULL, next_try=?2"
		" WHERE rowid=?3 AND status='running'",
		table
	);
	dm_db_run(db, sql, "sll", from, dm_now() + delay_s, id);
	return dm_db_changes(db) == 1;
}

int dm_lease_recover(dm_db* db, const char* table, const char* from, int all) {
	char sql[320];
	snprintf(
		sql, sizeof sql,
		"UPDATE %s SET status=?1, lease_owner=NULL, lease_until=NULL"
		" WHERE status='running'%s",
		table, all ? "" : " AND lease_until<?2"
	);
	if (all)
		dm_db_run(db, sql, "s", from);
	else
		dm_db_run(db, sql, "sl", from, dm_now());
	return (int) dm_db_changes(db);
}

int dm_job_enqueue(dm_db* db, const char* stage, int64_t ref) {
	return dm_db_run(
		db, "INSERT OR IGNORE INTO jobs(stage, ref, updated) VALUES(?,?,?)", "sll", stage, ref,
		dm_now()
	);
}

const char* dm_stage_table(const char* stage) {
	if (strcmp(stage, "resolve") == 0) return "sources";
	if (strcmp(stage, "fetch") == 0) return "items";
	if (strcmp(stage, "upload") == 0) return "shards";
	return "jobs";
}

static int count_cb(void* u, sqlite3_stmt* st) {
	dm_counts* c = u;
	const char* s = (const char*) sqlite3_column_text(st, 0);
	int64_t n = sqlite3_column_int64(st, 1);
	if (!s) return 0;
	if (!strcmp(s, "pending") || !strcmp(s, "sealed"))
		c->pending += n;
	else if (!strcmp(s, "running"))
		c->running += n;
	else if (!strcmp(s, "done") || !strcmp(s, "uploaded"))
		c->done += n;
	else if (!strcmp(s, "failed"))
		c->failed += n;
	else if (!strcmp(s, "discarded"))
		c->discarded += n;
	return 0;
}

int dm_stage_counts(dm_db* db, const char* stage, dm_counts* c) {
	memset(c, 0, sizeof *c);
	const char* t = dm_stage_table(stage);
	char sql[200];
	if (!strcmp(t, "jobs"))
		return dm_db_each(
			db, "SELECT status, count(*) FROM jobs WHERE stage=? GROUP BY status", "s", count_cb, c,
			stage
		);
	snprintf(
		sql, sizeof sql, "SELECT status, count(*) FROM %s%s GROUP BY status", t,
		!strcmp(t, "sources") ? " WHERE disabled=0" : ""
	);
	return dm_db_each(db, sql, "", count_cb, c);
}

// #endregion

// #region families

static pthread_mutex_t family_mu = PTHREAD_MUTEX_INITIALIZER;

// a binary whose split froze: a snapshot priced, or a price job running or done
#define PRICED_SQL                                                                                 \
	"EXISTS (SELECT 1 FROM snapshots sn WHERE sn.binary=binaries.id AND (sn.status='priced' OR"    \
	" EXISTS (SELECT 1 FROM jobs j WHERE j.stage='price' AND j.ref=sn.id AND j.status IN"          \
	" ('running','done'))))"

int dm_split_of_sha(const char* sha) {
	char h[9];
	memcpy(h, sha, 8);
	h[8] = 0;
	unsigned long v = strtoul(h, NULL, 16) % 100;
	return v < 70 ? 0 : v < 85 ? 1 : 2;
}

static int64_t band_hash(const uint32_t* mh, int band) {
	uint64_t h = 1469598103934665603ULL ^ (uint64_t) band;
	for (int i = 0; i < 4; i++) {
		h ^= mh[band * 4 + i];
		h *= 1099511628211ULL;
	}
	return (int64_t) h;
}

typedef struct {
	int64_t ids[4096];
	int n;
} idlist;

static int collect_cb(void* u, sqlite3_stmt* st) {
	idlist* l = u;
	if (l->n < 4096) l->ids[l->n++] = sqlite3_column_int64(st, 0);
	return 0;
}

typedef struct {
	int64_t fams[256];
	int n;
} famset;

static int64_t family_root_of(dm_db* db, int64_t f) {
	for (int i = 0; i < 64; i++) {
		int64_t m = dm_db_i64(db, 0, "SELECT merged_into FROM families WHERE id=?", "l", f);
		if (!m) return f;
		f = m;
	}
	return f;
}

static void fam_add(famset* s, int64_t f) {
	for (int i = 0; i < s->n; i++)
		if (s->fams[i] == f) return;
	if (s->n < 256) s->fams[s->n++] = f;
}

static int load_minhash(dm_db* db, int64_t id, uint32_t out[64]) {
	sqlite3_stmt* st;
	int ok = 0;
	if (sqlite3_prepare_v2(db->h, "SELECT minhash FROM binaries WHERE id=?", -1, &st, NULL))
		return 0;
	sqlite3_bind_int64(st, 1, id);
	if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_bytes(st, 0) == 256) {
		memcpy(out, sqlite3_column_blob(st, 0), 256);
		ok = 1;
	}
	sqlite3_finalize(st);
	return ok;
}

static int family_assign_locked(dm_db* db, int64_t id, const char* lineage_key, dm_error* err) {
	uint32_t mh[64];
	char sha[65];
	if (!load_minhash(db, id, mh))
		return dm_err_set(err, DM_EINVAL, "binary %lld has no minhash", (long long) id);
	if (dm_db_str(db, sha, sizeof sha, "SELECT sha256 FROM binaries WHERE id=?", "l", (int64_t) id))
		return dm_err_set(err, DM_EINVAL, "binary %lld not found", (long long) id);

	idlist* cand = malloc(sizeof *cand);
	if (!cand) return dm_err_set(err, DM_ENOMEM, "out of memory");
	cand->n = 0;
	for (int b = 0; b < 16; b++)
		dm_db_each(
			db, "SELECT DISTINCT binary FROM lsh WHERE band=? AND h=? AND binary<>?", "ill",
			collect_cb, cand, b, band_hash(mh, b), id
		);

	famset fs = {{0}, 0};
	int64_t near_dup = 0;
	for (int i = 0; i < cand->n; i++) {
		uint32_t other[64];
		if (!load_minhash(db, cand->ids[i], other)) continue;
		double j = dm_minhash_jaccard(mh, other);
		if (j >= 0.9 && (!near_dup || cand->ids[i] < near_dup)) near_dup = cand->ids[i];
		if (j >= 0.5) {
			int64_t f =
				dm_db_i64(db, 0, "SELECT family FROM binaries WHERE id=?", "l", cand->ids[i]);
			if (f) fam_add(&fs, family_root_of(db, f));
		}
	}
	free(cand);
	if (lineage_key && *lineage_key) {
		int64_t f = dm_db_i64(
			db, 0,
			"SELECT b.family FROM binaries b JOIN items i ON i.id=b.first_item"
			" WHERE i.lineage_key=? AND b.family IS NOT NULL AND b.id<>? LIMIT 1",
			"sl", lineage_key, id
		);
		if (f) fam_add(&fs, family_root_of(db, f));
	}

	if (dm_db_begin(db)) return dm_err_set(err, DM_EIO, "begin: %s", sqlite3_errmsg(db->h));
	int64_t fam = 0;
	if (fs.n == 0) {
		int split = dm_split_of_sha(sha);
		dm_db_run(
			db, "INSERT INTO families(root_binary, size, split) VALUES(?,1,?)", "li", id, split
		);
		fam = dm_db_last_id(db);
	}
	else {
		fam = fs.fams[0];
		for (int i = 1; i < fs.n; i++)
			if (fs.fams[i] < fam) fam = fs.fams[i];
		int fsplit = (int) dm_db_i64(db, 0, "SELECT split FROM families WHERE id=?", "l", fam);
		for (int i = 0; i < fs.n; i++) {
			if (fs.fams[i] == fam) continue;
			dm_db_run(db, "UPDATE families SET merged_into=? WHERE id=?", "ll", fam, fs.fams[i]);
			int64_t kept = dm_db_i64(
				db, 0, "SELECT count(*) FROM binaries WHERE family=? AND " PRICED_SQL, "l",
				fs.fams[i]
			);
			dm_db_run(
				db,
				"UPDATE binaries SET family=?,"
				" split=CASE WHEN " PRICED_SQL " THEN split ELSE ? END WHERE family=?",
				"lil", fam, fsplit, fs.fams[i]
			);
			dm_db_event(
				db, "info",
				"family %lld merged into %lld (binary %lld); %lld priced binaries"
				" keep their split",
				(long long) fs.fams[i], (long long) fam, (long long) id, (long long) kept
			);
		}
	}
	int split = (int) dm_db_i64(db, 0, "SELECT split FROM families WHERE id=?", "l", fam);
	dm_db_run(
		db,
		"UPDATE binaries SET family=?,"
		" split=CASE WHEN " PRICED_SQL " THEN split ELSE ? END, near_dup_of=? WHERE id=?",
		"lill", fam, split, near_dup, id
	);
	if (near_dup == 0) dm_db_run(db, "UPDATE binaries SET near_dup_of=NULL WHERE id=?", "l", id);
	dm_db_run(
		db,
		"UPDATE families SET size=(SELECT count(*) FROM binaries WHERE family=?1),"
		" mixed=(SELECT count(DISTINCT split) FROM binaries WHERE family=?1)>1 WHERE id=?1",
		"l", fam
	);
	dm_db_run(db, "DELETE FROM lsh WHERE binary=?", "l", id);
	for (int b = 0; b < 16; b++)
		dm_db_run(
			db, "INSERT INTO lsh(band, h, binary) VALUES(?,?,?)", "ill", b, band_hash(mh, b), id
		);
	if (dm_db_commit(db)) {
		dm_db_rollback(db);
		return dm_err_set(err, DM_EIO, "commit: %s", sqlite3_errmsg(db->h));
	}
	return (int) fam;
}

int dm_family_assign(dm_db* db, int64_t binary_id, const char* lineage_key, dm_error* err) {
	pthread_mutex_lock(&family_mu);
	int rc = family_assign_locked(db, binary_id, lineage_key, err);
	pthread_mutex_unlock(&family_mu);
	return rc;
}

// #endregion
