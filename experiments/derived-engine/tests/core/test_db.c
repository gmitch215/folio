#include "../../src/core/db.h"
#include "core_test.h"

#include <pthread.h>
#include <sched.h>

static dm_db* open_at(const char* root) {
	char p[700];
	dm_error e;
	dm_db* db = NULL;
	snprintf(p, sizeof p, "%s/state/engine.db", root);
	if (dm_db_open(p, &db, &e)) {
		fprintf(stderr, "open: %s\n", e.msg);
		exit(2);
	}
	return db;
}

static int collect(void* u, sqlite3_stmt* st) {
	int* n = u;
	*n += sqlite3_column_int(st, 0);
	return 0;
}

static int plan_cb(void* u, sqlite3_stmt* st) {
	const char* d = (const char*) sqlite3_column_text(st, 3);
	if (d) strncat((char*) u, d, 399 - strlen((char*) u));
	return 0;
}

static void test_open_and_statements(const char* root) {
	dm_db* db = open_at(root);
	CHECK(dm_db_version(db) == DM_DB_VERSION);
	char mode[16];
	dm_db_str(db, mode, sizeof mode, "PRAGMA journal_mode", "");
	CHECK(!strcmp(mode, "wal"));
	CHECK(dm_db_i64(db, 0, "PRAGMA busy_timeout", "") == 5000);
	dm_db* db2 = open_at(root);
	CHECK(dm_db_version(db2) == DM_DB_VERSION);
	// the cover pass's per-row lookups must be index searches, never scans
	char plan[400] = "";
	dm_db_each(
		db, "EXPLAIN QUERY PLAN SELECT 1 FROM binary_sources WHERE item=7", "", plan_cb, plan
	);
	CHECK(strstr(plan, "binary_sources_item") != NULL);
	plan[0] = 0;
	dm_db_each(
		db,
		"EXPLAIN QUERY PLAN SELECT owner_id FROM spool_files WHERE owner_kind='item' AND"
		" uploaded=0 AND reaped=0",
		"", plan_cb, plan
	);
	CHECK(strstr(plan, "spool_files_open") != NULL);
	// the database is created group-writable; the umask narrows it when no ACL shares ROOT
	char dbf[700];
	struct stat dst;
	mode_t old = umask(0);
	dm_db* dbm = NULL;
	dm_error me;
	snprintf(dbf, sizeof dbf, "%s/state/mode.db", root);
	CHECK(
		dm_db_open(dbf, &dbm, &me) == DM_OK && stat(dbf, &dst) == 0 && (dst.st_mode & 0777) == 0664
	);
	if (dbm) dm_db_close(dbm);
	umask(old);
	dm_db_close(db2);

	size_t ntables =
		(size_t) dm_db_i64(db, 0, "SELECT count(*) FROM sqlite_master WHERE type='table'", "");
	CHECK(ntables >= 22);
	static const char* const want[] = {"meta",
									   "runs",
									   "control",
									   "sources",
									   "items",
									   "binaries",
									   "binary_sources",
									   "families",
									   "runs_dyn",
									   "snapshots",
									   "snap_stats",
									   "codegen",
									   "shards",
									   "spool_files",
									   "discovery",
									   "analysis_runs",
									   "events",
									   "jobs",
									   "lsh",
									   "bstat",
									   "quota",
									   NULL};
	int all = 1;
	for (int i = 0; want[i]; i++)
		all &=
			dm_db_i64(db, 0, "SELECT count(*) FROM sqlite_master WHERE name=?", "s", want[i]) == 1;
	CHECK(all);

	CHECK(dm_db_run(db, "INSERT INTO meta(k, v) VALUES(?, ?)", "ss", "a", "one") == DM_OK);
	CHECK(dm_db_run(db, "INSERT INTO meta(k, v) VALUES(?, ?)", "sn", "b") == DM_OK);
	char v[16];
	CHECK(
		dm_db_str(db, v, sizeof v, "SELECT v FROM meta WHERE k=?", "s", "a") == 0 &&
		!strcmp(v, "one")
	);
	CHECK(dm_db_str(db, v, sizeof v, "SELECT v FROM meta WHERE k=?", "s", "b") == 1);
	CHECK(dm_db_str(db, v, sizeof v, "SELECT v FROM meta WHERE k=?", "s", "zz") == 1);
	CHECK(dm_db_i64(db, -7, "SELECT 1 WHERE 0", "") == -7);
	CHECK(dm_db_i64(db, 0, "SELECT ?", "l", (int64_t) 1 << 40) == (int64_t) 1 << 40);
	CHECK(dm_db_run(db, "INSERT INTO nope VALUES(1)", "") == DM_EIO);
	CHECK(dm_db_run(db, "SELECT ?", "x", 1) == DM_EIO);
	uint8_t blob[4] = {1, 2, 3, 4};
	dm_db_run(db, "CREATE TABLE tb(b BLOB, d REAL, i INTEGER)", "");
	CHECK(dm_db_run(db, "INSERT INTO tb VALUES(?,?,?)", "bdi", blob, (size_t) 4, 2.5, 7) == DM_OK);
	CHECK(dm_db_i64(db, 0, "SELECT length(b)*10+i FROM tb", "") == 47);

	int sum = 0;
	dm_db_run(db, "CREATE TABLE nums(n INTEGER)", "");
	for (int i = 1; i <= 5; i++) dm_db_run(db, "INSERT INTO nums VALUES(?)", "i", i);
	CHECK(
		dm_db_each(db, "SELECT n FROM nums WHERE n>?", "i", collect, &sum, 2) == DM_OK && sum == 12
	);

	CHECK(dm_db_begin(db) == DM_OK);
	dm_db_run(db, "INSERT INTO nums VALUES(100)", "");
	dm_db_rollback(db);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM nums", "") == 5);
	CHECK(dm_db_begin(db) == DM_OK);
	dm_db_run(db, "INSERT INTO nums VALUES(100)", "");
	CHECK(dm_db_commit(db) == DM_OK && dm_db_i64(db, 0, "SELECT count(*) FROM nums", "") == 6);
	dm_db_run(db, "DELETE FROM nums WHERE n>50", "");
	CHECK(dm_db_changes(db) == 1);
	dm_db_run(db, "INSERT INTO nums VALUES(9)", "");
	CHECK(dm_db_last_id(db) > 0);
	dm_db_event(db, "info", "hello %d", 5);
	CHECK(dm_db_str(db, v, sizeof v, "SELECT msg FROM events", "") == 0 && !strcmp(v, "hello 5"));
	dm_db_close(db);
}

static void test_migration_from_zero(const char* root) {
	char p[700];
	snprintf(p, sizeof p, "%s/state/old.db", root);
	sqlite3* h;
	sqlite3_open(p, &h);
	sqlite3_exec(h, "CREATE TABLE legacy(x); PRAGMA user_version=0", NULL, NULL, NULL);
	sqlite3_close(h);
	dm_db* db = NULL;
	dm_error e;
	CHECK(dm_db_open(p, &db, &e) == DM_OK && dm_db_version(db) == DM_DB_VERSION);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM sqlite_master WHERE name IN ('legacy','jobs','runs')", ""
		) == 3
	);
	dm_db_close(db);
	CHECK(dm_db_open("/proc/zz/nope.db", &db, &e) != DM_OK);
}

static void test_control_and_settings(const char* root) {
	dm_db* db = open_at(root);
	char v[300];
	dm_error e;
	CHECK(dm_ctl_get(db, "k", v, sizeof v) != 0);
	dm_ctl_put(db, "k", "1");
	dm_ctl_put(db, "k", "2");
	CHECK(dm_ctl_get(db, "k", v, sizeof v) == 0 && !strcmp(v, "2") && dm_ctl_i64(db, "k", 9) == 2);
	dm_ctl_del(db, "k");
	CHECK(dm_ctl_i64(db, "k", 9) == 9);

	dm_cfg c;
	CHECK(dm_cfg_load(db, &c) == DM_OK);
	CHECK(
		c.cpu_slots == 8 && c.fetch_parallel == 3 && c.dyn_parallel == 2 && c.net_rate == 4 << 20
	);
	CHECK(c.mem_cap == 7LL << 30 && c.spool_cap == 60LL << 30 && c.min_free_root == 300LL << 30);
	CHECK(c.min_free_sys == 30LL << 30 && c.pack_level == 15 && c.pack_target == 512LL << 20);
	CHECK(c.pack_age == 3600 && c.codegen_quota == 6000 && c.analysis_every == 7200);
	CHECK(
		c.sample_threshold == 2048 && c.sample_cap == 600000 && c.gpu == 1 && c.max_attempts == 5
	);
	CHECK(!strcmp(c.stages, "all") && !strcmp(c.reap_mode, "dry") && c.family_cap == 40);
	CHECK(!strcmp(c.dyn_inputs, "noargs,help,version,stdin-text,stdin-bin"));

	CHECK(dm_set_put(db, "cpu_slots", "4", &e) == DM_OK);
	CHECK(dm_set_put(db, "net_rate", "10M", &e) == DM_OK);
	CHECK(dm_set_put(db, "reap_mode", "on", &e) == DM_OK);
	CHECK(dm_set_put(db, "gpu", "off", &e) == DM_OK);
	CHECK(dm_set_put(db, "stages", "fetch,static", &e) == DM_OK);
	CHECK(dm_set_put(db, "dyn_inputs", "noargs", &e) == DM_OK);
	dm_cfg_load(db, &c);
	CHECK(c.cpu_slots == 4 && c.net_rate == 10 << 20 && !strcmp(c.reap_mode, "on") && c.gpu == 0);
	CHECK(!strcmp(c.stages, "fetch,static") && !strcmp(c.dyn_inputs, "noargs"));

	CHECK(dm_set_put(db, "cpu_slots", "0", &e) == DM_EINVAL);
	CHECK(dm_set_put(db, "cpu_slots", "abc", &e) == DM_EINVAL);
	CHECK(dm_set_put(db, "cpu_slots", "999", &e) == DM_EINVAL);
	CHECK(dm_set_put(db, "net_rate", "fast", &e) == DM_EINVAL);
	CHECK(dm_set_put(db, "reap_mode", "yes", &e) == DM_EINVAL);
	CHECK(dm_set_put(db, "gpu", "maybe", &e) == DM_EINVAL);
	CHECK(dm_set_put(db, "stages", "fetch,bogus", &e) == DM_EINVAL && strstr(e.msg, "stages"));
	CHECK(dm_set_put(db, "dyn_inputs", "", &e) == DM_EINVAL);
	CHECK(dm_set_put(db, "nonsense", "1", &e) == DM_EINVAL);
	CHECK(dm_set_get(db, "nonsense", v, sizeof v) == -1);
	CHECK(dm_set_get(db, "pack_age", v, sizeof v) == 0 && !strcmp(v, "3600"));
	size_t n;
	const dm_setting* s = dm_settings(&n);
	CHECK(n >= 20 && s[0].key);
	dm_db_close(db);
}

typedef struct {
	dm_db* db;
	char owner[16];
	int64_t got[400];
	int n;
} claimer;

static void* claim_loop(void* p) {
	claimer* c = p;
	int64_t id;
	while (dm_lease_claim(c->db, "jobs", "pending", "stage='race'", c->owner, 600, &id) == 1) {
		c->got[c->n++] = id;
		sched_yield();
	}
	return NULL;
}

static void test_leases(const char* root) {
	dm_db* db = open_at(root);
	int64_t id;
	CHECK(dm_lease_claim(db, "jobs", "pending", "stage='x'", "o1", 60, &id) == 0);
	for (int i = 1; i <= 3; i++) dm_job_enqueue(db, "x", i);
	dm_job_enqueue(db, "x", 2);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM jobs WHERE stage='x'", "") == 3);

	CHECK(dm_lease_claim(db, "jobs", "pending", "stage='x'", "o1", 60, &id) == 1);
	CHECK(dm_db_i64(db, 0, "SELECT ref FROM jobs WHERE id=?", "l", id) == 1);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT status='running' AND lease_owner='o1' AND lease_until>? FROM jobs WHERE id=?",
			"ll", dm_now(), id
		) == 1
	);
	CHECK(
		dm_lease_renew(db, "jobs", id, "o1", 300) == 1 &&
		dm_lease_renew(db, "jobs", id, "other", 300) == 0
	);
	CHECK(dm_lease_done(db, "jobs", id, "other", "done") == 0);
	CHECK(dm_lease_done(db, "jobs", id, "o1", "done") == 1);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT status='done' AND lease_owner IS NULL FROM jobs WHERE id=?", "l", id
		) == 1
	);

	int64_t id2;
	CHECK(dm_lease_claim(db, "jobs", "pending", "stage='x'", "o2", 60, &id2) == 1 && id2 != id);
	CHECK(dm_lease_fail(db, "jobs", id2, "o2", "pending", "boom", 3) == 1);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT attempts=1 AND status='pending' AND error='boom' FROM jobs WHERE id=?",
			"l", id2
		) == 1
	);
	int64_t nt = dm_db_i64(db, 0, "SELECT next_try FROM jobs WHERE id=?", "l", id2);
	CHECK(nt >= dm_now() + 59 && nt <= dm_now() + 61);
	CHECK(dm_lease_claim(db, "jobs", "pending", "stage='x' AND ref=2", "o2", 60, &id) == 0);
	dm_db_run(db, "UPDATE jobs SET next_try=0 WHERE id=?", "l", id2);
	CHECK(dm_lease_claim(db, "jobs", "pending", "stage='x' AND ref=2", "o2", 60, &id) == 1);
	dm_lease_fail(db, "jobs", id, "o2", "pending", "boom2", 3);
	nt = dm_db_i64(db, 0, "SELECT next_try FROM jobs WHERE id=?", "l", id2);
	CHECK(nt >= dm_now() + 119 && nt <= dm_now() + 121);
	dm_db_run(db, "UPDATE jobs SET next_try=0 WHERE id=?", "l", id2);
	dm_lease_claim(db, "jobs", "pending", "stage='x' AND ref=2", "o2", 60, &id);
	dm_lease_fail(db, "jobs", id, "o2", "pending", "last", 3);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT status='failed' AND attempts=3 AND error='last' FROM jobs WHERE id=?",
			"l", id2
		) == 1
	);
	dm_db_run(db, "UPDATE jobs SET status='pending', attempts=0, next_try=0 WHERE id=?", "l", id2);
	CHECK(dm_lease_claim(db, "jobs", "pending", "stage='x' AND ref=2", "o4", 60, &id) == 1);
	CHECK(dm_lease_discard(db, "jobs", id, "other", "no") == 0);
	CHECK(dm_lease_discard(db, "jobs", id, "o4", "by design") == 1);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT status='discarded' AND attempts=0 AND error='by design' AND lease_owner IS NULL"
			" FROM jobs WHERE id=?",
			"l", id
		) == 1
	);

	CHECK(dm_backoff_s(1) == 60 && dm_backoff_s(2) == 120 && dm_backoff_s(3) == 240);
	CHECK(
		dm_backoff_s(8) == 7680 && dm_backoff_s(9) == 15360 && dm_backoff_s(10) == 21600 &&
		dm_backoff_s(50) == 21600
	);

	int64_t id3;
	CHECK(dm_lease_claim(db, "jobs", "pending", "stage='x'", "o3", 60, &id3) == 1);
	CHECK(dm_lease_release(db, "jobs", id3, "pending", 90) == 1);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT attempts=0 AND status='pending' AND next_try>? FROM jobs WHERE id=?",
			"ll", dm_now() + 80, id3
		) == 1
	);

	dm_db_run(
		db, "UPDATE jobs SET status='running', lease_owner='dead', lease_until=? WHERE id=?", "ll",
		dm_now() - 5, id3
	);
	CHECK(dm_lease_recover(db, "jobs", "pending", 0) == 1);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT status='pending' AND lease_owner IS NULL FROM jobs WHERE id=?", "l", id3
		) == 1
	);
	dm_db_run(
		db, "UPDATE jobs SET status='running', lease_owner='alive', lease_until=? WHERE id=?", "ll",
		dm_now() + 500, id3
	);
	CHECK(dm_lease_recover(db, "jobs", "pending", 0) == 0);
	CHECK(dm_lease_recover(db, "jobs", "pending", 1) == 1);

	dm_db_run(db, "INSERT INTO shards(kind, path, status) VALUES('static', '/x', 'sealed')", "");
	int64_t sid;
	CHECK(dm_lease_claim(db, "shards", "sealed", NULL, "u1", 60, &sid) == 1);
	CHECK(dm_lease_done(db, "shards", sid, "u1", "uploaded") == 1);
	dm_db_run(
		db,
		"INSERT INTO sources(id, kind, status) VALUES('s1', 'url-list', 'pending'), ('s2', "
		"'url-list', 'pending')",
		""
	);
	dm_db_run(db, "UPDATE sources SET disabled=1 WHERE id='s1'", "");
	int64_t src;
	CHECK(dm_lease_claim(db, "sources", "pending", "disabled=0", "r1", 60, &src) == 1);
	CHECK(dm_db_i64(db, 0, "SELECT id='s2' FROM sources WHERE rowid=?", "l", src) == 1);
	CHECK(dm_lease_claim(db, "sources", "pending", "disabled=0", "r1", 60, &src) == 0);

	dm_counts cn;
	dm_stage_counts(db, "x", &cn);
	CHECK(cn.done == 1 && cn.failed == 0 && cn.discarded == 1 && cn.pending == 1);
	dm_stage_counts(db, "upload", &cn);
	CHECK(cn.done == 1 && cn.pending == 0);
	dm_stage_counts(db, "resolve", &cn);
	CHECK(cn.running == 1 && cn.pending == 0);
	CHECK(!strcmp(dm_stage_table("fetch"), "items") && !strcmp(dm_stage_table("static"), "jobs"));

	for (int i = 0; i < 400; i++) dm_job_enqueue(db, "race", i);
	claimer a = {open_at(root), "ra", {0}, 0}, b = {open_at(root), "rb", {0}, 0};
	pthread_t ta, tb;
	pthread_create(&ta, NULL, claim_loop, &a);
	pthread_create(&tb, NULL, claim_loop, &b);
	pthread_join(ta, NULL);
	pthread_join(tb, NULL);
	int dup = 0;
	for (int i = 0; i < a.n; i++)
		for (int k = 0; k < b.n; k++) dup += a.got[i] == b.got[k];
	CHECK(a.n + b.n == 400 && dup == 0);
	printf("claims split %d / %d\n", a.n, b.n);
	dm_db_close(a.db);
	dm_db_close(b.db);
	dm_db_close(db);
}

static int64_t add_bin(dm_db* db, const char* sha, const uint32_t* mh, int64_t item) {
	dm_db_run(
		db, "INSERT INTO binaries(sha256, size, minhash, first_item) VALUES(?,1,?,?)", "sbl", sha,
		mh, (size_t) 256, item
	);
	return dm_db_last_id(db);
}

static void fill(uint32_t* mh, uint32_t seed) {
	for (int i = 0; i < 64; i++) mh[i] = seed * 1000003u + (uint32_t) i * 7919u + 13u;
}

static void test_families(const char* root) {
	dm_db* db = open_at(root);
	dm_error e;
	uint32_t a[64], b[64], c[64], d[64], u[64];
	fill(a, 1);
	memcpy(b, a, sizeof a);
	b[3] ^= 0xffff;
	b[40] ^= 0xffff;
	b[63] ^= 0xffff;
	fill(u, 99);
	memcpy(c, a, sizeof a);
	for (int i = 0; i < 32; i++) c[i] = 5000000u + (uint32_t) i;
	memcpy(d, u, sizeof u);
	for (int i = 0; i < 32; i++) d[i] = 6000000u + (uint32_t) i;

	int64_t ia = add_bin(db, "00000000aaaa", a, 0);
	int fa = dm_family_assign(db, ia, NULL, &e);
	CHECK(fa > 0);
	CHECK(dm_db_i64(db, -1, "SELECT near_dup_of IS NULL FROM binaries WHERE id=?", "l", ia) == 1);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM lsh WHERE binary=?", "l", ia) == 16);

	int64_t ib = add_bin(db, "00000046bbbb", b, 0);
	int fb = dm_family_assign(db, ib, NULL, &e);
	CHECK(fb == fa);
	CHECK(dm_db_i64(db, 0, "SELECT near_dup_of FROM binaries WHERE id=?", "l", ib) == ia);

	int64_t ic = add_bin(db, "00000055cccc", c, 0);
	int fc = dm_family_assign(db, ic, NULL, &e);
	CHECK(fc == fa);
	CHECK(dm_db_i64(db, -1, "SELECT near_dup_of IS NULL FROM binaries WHERE id=?", "l", ic) == 1);

	int64_t iu = add_bin(db, "00000046dddd", u, 0);
	int fu = dm_family_assign(db, iu, NULL, &e);
	CHECK(fu > 0 && fu != fa);
	CHECK(dm_db_i64(db, 0, "SELECT split FROM families WHERE id=?", "l", fu) == 1);
	CHECK(dm_db_i64(db, 0, "SELECT split FROM families WHERE id=?", "l", fa) == 0);

	// shares half its positions with a (second half) and half with u (first half): merges both
	uint32_t m[64];
	for (int i = 0; i < 32; i++) m[i] = u[i];
	for (int i = 32; i < 64; i++) m[i] = a[i];
	int64_t im = add_bin(db, "00000063eeee", m, 0);
	int fm = dm_family_assign(db, im, NULL, &e);
	CHECK(fm == fa);
	CHECK(dm_db_i64(db, 0, "SELECT merged_into FROM families WHERE id=?", "l", fu) == fa);
	CHECK(
		dm_db_i64(db, 0, "SELECT family=? AND split=0 FROM binaries WHERE id=?", "ll", fa, iu) == 1
	);
	CHECK(dm_db_i64(db, 0, "SELECT size FROM families WHERE id=?", "l", fa) == 5);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM events WHERE msg LIKE 'family % merged into %'", ""
		) == 1
	);

	uint32_t lone[64];
	fill(lone, 7777);
	int64_t il = add_bin(db, "00000010ffff", lone, 0);
	int fl = dm_family_assign(db, il, NULL, &e);
	CHECK(fl > 0 && fl != fa);

	// lineage alone joins unrelated binaries
	dm_db_run(
		db,
		"INSERT INTO items(id, source, url, lineage_key) VALUES(1,'s','u1','pkg'), "
		"(2,'s','u2','pkg')",
		""
	);
	uint32_t p1[64], p2[64];
	fill(p1, 31337);
	fill(p2, 4242);
	int64_t i1 = add_bin(db, "00000020aaaa", p1, 1);
	int f1 = dm_family_assign(db, i1, "pkg", &e);
	int64_t i2 = add_bin(db, "00000021bbbb", p2, 2);
	int f2 = dm_family_assign(db, i2, "pkg", &e);
	CHECK(f1 > 0 && f2 == f1);

	int64_t nominh = 0;
	dm_db_run(db, "INSERT INTO binaries(sha256, size) VALUES('00000030', 1)", "");
	nominh = dm_db_last_id(db);
	CHECK(dm_family_assign(db, nominh, NULL, &e) == DM_EINVAL);
	CHECK(dm_family_assign(db, 99999, NULL, &e) == DM_EINVAL);

	CHECK(dm_split_of_sha("00000000") == 0 && dm_split_of_sha("00000045") == 0);
	CHECK(dm_split_of_sha("00000046") == 1 && dm_split_of_sha("00000054") == 1);
	CHECK(dm_split_of_sha("00000055") == 2 && dm_split_of_sha("00000063") == 2);
	CHECK(dm_split_of_sha("00000064") == 0);
	dm_db_close(db);
}

// a priced binary keeps its split through a family merge; unpriced members take the older family's
static void test_split_freeze(const char* root) {
	dm_db* db = open_at(root);
	dm_error e;
	uint32_t a[64], b[64], c[64];
	for (int i = 0; i < 64; i++) {
		a[i] = 900000u + (uint32_t) i;
		b[i] = 910000u + (uint32_t) i;
	}
	for (int i = 28; i < 36; i++) b[i] = a[i];
	for (int i = 0; i < 64; i++) c[i] = i < 36 ? a[i] : b[i];

	int64_t ia = add_bin(db, "00000000f001", a, 0);
	int fa = dm_family_assign(db, ia, NULL, &e);
	int64_t ib = add_bin(db, "00000055f002", b, 0);
	int fb = dm_family_assign(db, ib, NULL, &e);
	CHECK(fa > 0 && fb > 0 && fb != fa);
	int64_t id = add_bin(db, "00000056f003", b, 0);
	int64_t id2 = add_bin(db, "00000057f004", b, 0);
	CHECK(dm_family_assign(db, id, NULL, &e) == fb && dm_family_assign(db, id2, NULL, &e) == fb);
	CHECK(dm_db_i64(db, -1, "SELECT split FROM binaries WHERE id=?", "l", id) == 2);

	// ib is priced; id2 has a price job running; id is untouched
	dm_db_run(db, "INSERT INTO snapshots(binary, status) VALUES(?, 'priced')", "l", ib);
	dm_db_run(db, "INSERT INTO snapshots(binary, status) VALUES(?, 'pending')", "l", id2);
	dm_db_run(
		db, "INSERT INTO jobs(stage, ref, status) VALUES('price', ?, 'running')", "l",
		dm_db_last_id(db)
	);

	int64_t ic = add_bin(db, "00000063f005", c, 0);
	CHECK(dm_family_assign(db, ic, NULL, &e) == fa);
	CHECK(dm_db_i64(db, 0, "SELECT merged_into FROM families WHERE id=?", "l", fb) == fa);
	CHECK(
		dm_db_i64(
			db, -1, "SELECT family=?1 AND split=2 FROM binaries WHERE id=?2", "ll", (int64_t) fa, ib
		) == 1
	);
	CHECK(
		dm_db_i64(
			db, -1, "SELECT family=?1 AND split=2 FROM binaries WHERE id=?2", "ll", (int64_t) fa,
			id2
		) == 1
	);
	CHECK(
		dm_db_i64(
			db, -1, "SELECT family=?1 AND split=0 FROM binaries WHERE id=?2", "ll", (int64_t) fa, id
		) == 1
	);
	CHECK(
		dm_db_i64(
			db, -1, "SELECT family=?1 AND split=0 FROM binaries WHERE id=?2", "ll", (int64_t) fa, ic
		) == 1
	);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM events WHERE msg LIKE '%2 priced binaries keep their split%'", ""
		) == 1
	);
	// the merged family now holds a test-split priced member beside train-split siblings: mixed, so
	// the frozen test leaves it out. A family whose members agree is not
	CHECK(dm_db_i64(db, -1, "SELECT mixed FROM families WHERE id=?", "l", (int64_t) fa) == 1);
	uint32_t z[64];
	for (int i = 0; i < 64; i++) z[i] = 5000000u + (uint32_t) i;
	int64_t iz = add_bin(db, "00000001f006", z, 0);
	int fz = dm_family_assign(db, iz, NULL, &e);
	CHECK(
		fz > 0 && dm_db_i64(db, -1, "SELECT mixed FROM families WHERE id=?", "l", (int64_t) fz) == 0
	);
	dm_db_close(db);
}

static void test_lab_setting(const char* root) {
	dm_db* db = open_at(root);
	dm_cfg c;
	dm_error e;
	dm_cfg_load(db, &c);
	CHECK(c.lab == 1);
	CHECK(dm_set_put(db, "lab", "off", &e) == DM_OK);
	dm_cfg_load(db, &c);
	CHECK(c.lab == 0);
	CHECK(dm_set_put(db, "lab", "sometimes", &e) == DM_EINVAL);
	dm_db_close(db);
}

// the night profile, evaluated in UTC so the cases need no zone data: overrides apply inside the
// window, a skip keeps the day profile until the window ends, and night off disables it
static void test_night(const char* root) {
	dm_db* db = open_at(root);
	dm_cfg c;
	dm_error e;
	CHECK(dm_set_put(db, "night", "on", &e) == DM_OK);
	CHECK(dm_set_put(db, "night_tz", "UTC", &e) == DM_OK);
	CHECK(dm_set_put(db, "night_tz", "../etc/passwd", &e) == DM_EINVAL);
	CHECK(dm_set_put(db, "night_tz", "Nowhere/Atlantis", &e) == DM_EINVAL);
	CHECK(dm_set_put(db, "night_window", "25:00-07:00", &e) == DM_EINVAL);
	CHECK(dm_set_put(db, "night_window", "07:00-07:00", &e) == DM_EINVAL);
	CHECK(dm_set_put(db, "night_profile", "cpu_slots=99", &e) == DM_EINVAL);
	CHECK(dm_set_put(db, "night_profile", "spool_cap=1T", &e) == DM_EINVAL);
	CHECK(dm_set_put(db, "night_profile", "cpu_slots", &e) == DM_EINVAL);
	CHECK(
		dm_set_put(
			db, "night_profile",
			"cpu_slots=12,fetch_parallel=8,dyn_parallel=6,net_rate=12M,gpu=off", &e
		) == DM_OK
	);
	CHECK(dm_set_put(db, "temp_trip", "200", &e) == DM_EINVAL);
	dm_tz_init(db);
	const int64_t night = 1795662000, day = 1795694400; // 2026-11-26 03:00 and 12:00 UTC
	dm_cfg d;
	CHECK(dm_cfg_load_at(db, &d, day) == DM_OK && !d.night);
	CHECK(
		dm_cfg_load_at(db, &c, night) == DM_OK && c.night && c.cpu_slots == 12 &&
		c.fetch_parallel == 8 && c.dyn_parallel == 6 && c.net_rate == 12LL << 20 && !c.gpu &&
		c.temp_trip == 96
	);
	int64_t until = 0;
	CHECK(dm_night_state(db, night, &until) == 1 && until == 1795676400);       // ends 07:00
	CHECK(dm_night_state(db, day, &until) == 0 && until == 1795647600 + 86400); // next 23:00
	CHECK(dm_night_state(db, 1795676340, NULL) == 1 && dm_night_state(db, 1795676400, NULL) == 0);
	// a skip at 03:00 lasts until that window ends; the next window is night again
	CHECK(dm_night_window_end(db, night) == 1795676400);
	CHECK(dm_night_window_end(db, day) == 1795676400 + 86400);
	dm_ctl_put(db, "night_skip_until", "1795676400");
	CHECK(
		dm_cfg_load_at(db, &c, night) == DM_OK && !c.night && c.cpu_slots == d.cpu_slots &&
		c.gpu == d.gpu
	);
	CHECK(dm_night_state(db, 1795647600 + 86400, NULL) == 1);
	dm_ctl_del(db, "night_skip_until");
	CHECK(dm_set_put(db, "night", "off", &e) == DM_OK);
	CHECK(dm_night_state(db, night, &until) == 0 && until == 0);
	CHECK(dm_set_put(db, "night", "on", &e) == DM_OK);
	// Chicago follows DST: 23:00 local is 05:00 UTC in November and 04:00 UTC in July
	CHECK(dm_set_put(db, "night_tz", "America/Chicago", &e) == DM_OK);
	dm_tz_init(db);
	CHECK(dm_night_state(db, 1795665600, NULL) == 0); // Nov 26 04:00 UTC is 22:00 CST
	CHECK(dm_night_state(db, 1795669200, NULL) == 1); // 05:00 UTC is 23:00 CST
	CHECK(dm_night_state(db, 1782876600, NULL) == 0); // Jul 1 03:30 UTC is 22:30 CDT
	CHECK(dm_night_state(db, 1782880200, NULL) == 1); // 04:30 UTC is 23:30 CDT
	dm_ctl_del(db, "night_tz");
	dm_ctl_del(db, "night");
	dm_db_close(db);
}

int main(void) {
	char root[600];
	make_root(root, sizeof root);
	test_open_and_statements(root);
	test_migration_from_zero(root);
	test_control_and_settings(root);
	test_leases(root);
	test_families(root);
	test_split_freeze(root);
	test_lab_setting(root);
	test_night(root);
	return t_done("test_db");
}
