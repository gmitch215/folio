#include "../../src/core/log.h"
#include "../../src/core/shard.h"
#include "../../src/pipeline/stage.h"
#include "../../src/scheduling/scheduler.h"
#include "../../vendor/zstd/lib/zstd.h"
#include "core_test.h"

#include <pthread.h>
#include <time.h>

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static int cur, peak, total_runs;

static void nap(int ms) {
	struct timespec ts = {0, ms * 1000000L};
	nanosleep(&ts, NULL);
}

// behaviour by ref: below 100 succeeds, 101 fails, 102 not built, 103 deferred, 104 released, 105
// slow, 106 discarded
static int fake_run(dm_sched* s, dm_db* db, dm_job* j, dm_error* err) {
	(void) s, (void) db;
	pthread_mutex_lock(&mu);
	cur++;
	if (cur > peak) peak = cur;
	total_runs++;
	pthread_mutex_unlock(&mu);
	nap(j->ref == 105 ? 400 : 30);
	pthread_mutex_lock(&mu);
	cur--;
	pthread_mutex_unlock(&mu);
	switch (j->ref) {
		case 101: return dm_err_set(err, DM_EIO, "boom");
		case 102: return dm_err_set(err, DM_ENOTSUP, "not built");
		case 103: j->deferred = 1; return DM_OK;
		case 104: j->release_s = 90; return DM_OK;
		case 106: return dm_err_set(err, DM_EDISCARD, "rejected by design");
		default: return DM_OK;
	}
}

typedef struct {
	char root[600], dbp[700];
	dm_db* db;
	dm_sched* s;
} env;

static void setup(env* v) {
	make_root(v->root, sizeof v->root);
	snprintf(v->dbp, sizeof v->dbp, "%s/state/engine.db", v->root);
	dm_error e;
	if (dm_db_open(v->dbp, &v->db, &e)) {
		fprintf(stderr, "%s\n", e.msg);
		exit(2);
	}
	v->s = dm_sched_new(v->dbp);
	dm_stage st = {"fake",    DM_SLOT_CPU, 0,    DM_PAUSE_CPU, 0,    "jobs",
				   "pending", NULL,        NULL, fake_run,     NULL, NULL};
	dm_sched_register(v->s, &st);
	cur = peak = total_runs = 0;
}

static void teardown(env* v) {
	dm_sched_wait_idle(v->s, 5);
	dm_sched_free(v->s);
	dm_db_close(v->db);
}

static void drive(env* v) {
	for (int i = 0; i < 400; i++) {
		int started = dm_sched_tick(v->s, v->db);
		dm_sched_wait_idle(v->s, 5);
		if (started == 0) break;
	}
}

static int64_t status_count(env* v, const char* stage, const char* status) {
	return dm_db_i64(
		v->db, 0, "SELECT count(*) FROM jobs WHERE stage=? AND status=?", "ss", stage, status
	);
}

static void test_caps(void) {
	env v;
	setup(&v);
	dm_error e;
	dm_set_put(v.db, "cpu_slots", "3", &e);
	for (int i = 1; i <= 20; i++) dm_job_enqueue(v.db, "fake", i);
	drive(&v);
	CHECK(status_count(&v, "fake", "done") == 20);
	CHECK(peak <= 3 && peak >= 2);
	CHECK(dm_sched_active(v.s) == 0 && dm_sched_slots_used(v.s, DM_SLOT_CPU) == 0);
	teardown(&v);
}

// a downstream stage with a steady backlog cannot keep an upstream stage off the slot past
// starve_ms
static void test_starvation(void) {
	env v;
	setup(&v);
	dm_error e;
	dm_stage st = {"fakeup",  DM_SLOT_CPU, 0,    DM_PAUSE_CPU, 0,    "jobs",
				   "pending", NULL,        NULL, fake_run,     NULL, NULL};
	dm_sched_register(v.s, &st);
	dm_set_put(v.db, "cpu_slots", "1", &e);
	dm_set_put(v.db, "starve_ms", "50", &e);
	for (int i = 1; i <= 8; i++) dm_job_enqueue(v.db, "fake", i);
	dm_job_enqueue(v.db, "fakeup", 1);
	// tick 1 reaches fake's claim only; fakeup's slot is full, so its wait starts now
	for (int t = 0; t < 4; t++) {
		dm_sched_tick(v.s, v.db);
		dm_sched_wait_idle(v.s, 5);
		nap(60);
	}
	CHECK(status_count(&v, "fakeup", "done") == 1);
	CHECK(status_count(&v, "fake", "pending") > 0);
	teardown(&v);
}

// uploads run upload_parallel at a time, with no cpu slot held
static void test_upload_parallel(void) {
	env v;
	setup(&v);
	dm_error e;
	dm_stage st = {"fakeup",  DM_SLOT_UPLOAD, 0,    0,        0,    "jobs",
				   "pending", NULL,           NULL, fake_run, NULL, NULL};
	dm_sched_register(v.s, &st);
	dm_set_put(v.db, "upload_parallel", "3", &e);
	dm_set_put(v.db, "cpu_slots", "1", &e);
	for (int i = 1; i <= 20; i++) dm_job_enqueue(v.db, "fakeup", i);
	drive(&v);
	CHECK(status_count(&v, "fakeup", "done") == 20);
	CHECK(peak <= 3 && peak >= 2);
	teardown(&v);
}

// m13 runs m13_parallel at a time, live
static void test_m13_parallel(void) {
	env v;
	setup(&v);
	dm_error e;
	dm_stage st = {"m13",     DM_SLOT_CPU, 0,    0,        1,    "jobs",
				   "pending", NULL,        NULL, fake_run, NULL, NULL};
	dm_sched_register(v.s, &st);
	for (int i = 1; i <= 10; i++) dm_job_enqueue(v.db, "m13", i);
	drive(&v);
	CHECK(status_count(&v, "m13", "done") == 10);
	CHECK(peak == 1);
	dm_set_put(v.db, "m13_parallel", "4", &e);
	peak = 0;
	for (int i = 11; i <= 30; i++) dm_job_enqueue(v.db, "m13", i);
	drive(&v);
	CHECK(status_count(&v, "m13", "done") == 30);
	CHECK(peak <= 4 && peak >= 2);
	teardown(&v);
}

static void test_own_rate(void) {
	dm_cfg c = {0};
	c.net_rate = 4 << 20, c.fetch_parallel = 4;
	CHECK(dm_sched_own_rate(&c, 0, 0, 0) == 0);
	CHECK(dm_sched_own_rate(&c, 2, 0, 0) == 2 << 20);
	CHECK(dm_sched_own_rate(&c, 0, 1, 0) == 4 << 20);
	// ten m13 restores from R2 are ten capped streams, not one
	CHECK(dm_sched_own_rate(&c, 0, 0, 10) == 10LL * (2 << 20));
	c.fetch_parallel = 0;
	CHECK(dm_sched_own_rate(&c, 1, 0, 1) == (4 << 20) + (2 << 20));
}

static void test_failure_and_retry(void) {
	env v;
	setup(&v);
	dm_error e;
	dm_job_enqueue(v.db, "fake", 101);
	drive(&v);
	CHECK(
		dm_db_i64(
			v.db, 0,
			"SELECT attempts=1 AND status='pending' AND error='boom' AND next_try>=? FROM jobs",
			"l", dm_now() + 59
		) == 1
	);
	CHECK(dm_sched_tick(v.s, v.db) == 0);
	dm_set_put(v.db, "max_attempts", "2", &e);
	dm_db_run(v.db, "UPDATE jobs SET next_try=0", "");
	drive(&v);
	CHECK(status_count(&v, "fake", "failed") == 1);
	CHECK(dm_db_i64(v.db, 0, "SELECT attempts=2 AND lease_owner IS NULL FROM jobs", "") == 1);
	teardown(&v);
}

// a stop exits 0; a stop that `derived restart` asked for exits DM_EXIT_RESTART (75) so systemd's
// Restart=on-failure starts the daemon again; both clear their keys
static void test_exit_code(void) {
	env v;
	setup(&v);
	dm_ctl_put(v.db, "stop", "1");
	CHECK(dm_daemon_exit_code(v.db) == 0);
	CHECK(dm_ctl_i64(v.db, "stop", -1) == -1);
	dm_ctl_put(v.db, "stop", "1");
	dm_ctl_put(v.db, "restart", "1");
	CHECK(dm_daemon_exit_code(v.db) == DM_EXIT_RESTART && DM_EXIT_RESTART == 75);
	CHECK(dm_ctl_i64(v.db, "restart", -1) == -1 && dm_ctl_i64(v.db, "stop", -1) == -1);
	char st[32] = "";
	dm_ctl_get(v.db, "daemon:state", st, sizeof st);
	CHECK(!strcmp(st, "restarting"));
	teardown(&v);
}

// a deliberate rejection ends discarded on the first run with its reason, no attempt counted
static void test_discard(void) {
	env v;
	setup(&v);
	dm_job_enqueue(v.db, "fake", 106);
	drive(&v);
	CHECK(
		dm_db_i64(
			v.db, 0,
			"SELECT status='discarded' AND attempts=0 AND error='rejected by design' AND"
			" lease_owner IS NULL FROM jobs",
			""
		) == 1
	);
	CHECK(total_runs == 1 && dm_sched_tick(v.s, v.db) == 0);
	teardown(&v);
}

// a job that ends in an error while the daemon is stopping was interrupted, not failed: it goes
// back to pending without an attempt (first live run, 2026-11-25)
static void test_failure_during_stop(void) {
	env v;
	setup(&v);
	dm_job_enqueue(v.db, "fake", 101);
	dm_stop_flag = 1;
	drive(&v);
	dm_stop_flag = 0;
	CHECK(
		dm_db_i64(
			v.db, 0, "SELECT attempts=0 AND status='pending' AND lease_owner IS NULL FROM jobs", ""
		) == 1
	);
	teardown(&v);
}

static void test_not_built_and_flags(void) {
	env v;
	setup(&v);
	dm_job_enqueue(v.db, "fake", 102);
	drive(&v);
	CHECK(dm_sched_not_built(v.s, "fake") == 1 && !dm_sched_not_built(v.s, "other"));
	CHECK(dm_db_i64(v.db, 0, "SELECT attempts=0 AND status='pending' FROM jobs", "") == 1);
	char b[8];
	CHECK(dm_ctl_get(v.db, "notbuilt:fake", b, sizeof b) == 0);
	dm_job_enqueue(v.db, "fake", 5);
	CHECK(dm_sched_tick(v.s, v.db) == 0);
	teardown(&v);

	setup(&v);
	for (int i = 1; i <= 3; i++) dm_job_enqueue(v.db, "fake", i);
	dm_ctl_put(v.db, "pause:fake", "1");
	CHECK(dm_sched_tick(v.s, v.db) == 0 && total_runs == 0);
	dm_ctl_del(v.db, "pause:fake");
	dm_ctl_put(v.db, "pause:all", "1");
	CHECK(dm_sched_tick(v.s, v.db) == 0);
	dm_ctl_del(v.db, "pause:all");
	dm_ctl_put(v.db, "pause:other", "1");
	CHECK(dm_sched_tick(v.s, v.db) > 0);
	dm_sched_wait_idle(v.s, 5);
	dm_ctl_del(v.db, "pause:other");

	dm_job_enqueue(v.db, "fake", 9);
	dm_sched_set_gov_mask(v.s, DM_PAUSE_CPU);
	CHECK(dm_sched_tick(v.s, v.db) == 0);
	dm_sched_set_gov_mask(v.s, DM_PAUSE_FETCH | DM_PAUSE_DYN);
	CHECK(dm_sched_tick(v.s, v.db) == 1);
	dm_sched_wait_idle(v.s, 5);
	CHECK(dm_sched_gov_mask(v.s) == (DM_PAUSE_FETCH | DM_PAUSE_DYN));
	dm_sched_set_gov_mask(v.s, 0);

	dm_job_enqueue(v.db, "fake", 10);
	dm_ctl_put(v.db, "stages", "static,fetch");
	CHECK(dm_sched_tick(v.s, v.db) == 0);
	dm_ctl_put(v.db, "stages", "all");
	dm_sched_set_stop(v.s, 1);
	CHECK(dm_sched_tick(v.s, v.db) == 0);
	dm_sched_set_stop(v.s, 0);
	CHECK(dm_sched_tick(v.s, v.db) == 1);
	dm_sched_wait_idle(v.s, 5);
	teardown(&v);
}

static void test_deferred_release_renew(void) {
	env v;
	setup(&v);
	dm_job_enqueue(v.db, "fake", 103);
	drive(&v);
	CHECK(status_count(&v, "fake", "running") == 1);
	char owner[40];
	dm_db_str(v.db, owner, sizeof owner, "SELECT lease_owner FROM jobs", "");
	int64_t id = dm_db_i64(v.db, 0, "SELECT id FROM jobs", "");
	CHECK(dm_lease_done(v.db, "jobs", id, owner, "done") == 1);

	dm_job_enqueue(v.db, "fake", 104);
	drive(&v);
	CHECK(
		dm_db_i64(
			v.db, 0,
			"SELECT attempts=0 AND status='pending' AND next_try>=? FROM jobs WHERE ref=104", "l",
			dm_now() + 89
		) == 1
	);

	dm_job_enqueue(v.db, "fake", 105);
	CHECK(dm_sched_tick(v.s, v.db) == 1);
	nap(50);
	dm_sched_renew_leases(v.s, v.db, 5000);
	CHECK(
		dm_db_i64(v.db, 0, "SELECT lease_until>? FROM jobs WHERE ref=105", "l", dm_now() + 1000) ==
		1
	);
	dm_sched_wait_idle(v.s, 5);
	CHECK(status_count(&v, "fake", "done") == 2);
	teardown(&v);
}

static void test_dyn_family_cap(void) {
	env v;
	setup(&v);
	for (int i = 1; i <= 6; i++) {
		dm_db_run(
			v.db, "INSERT INTO binaries(id, sha256, family) VALUES(?,?,?)", "isi", i,
			i == 1   ? "a1"
			: i == 2 ? "a2"
			: i == 3 ? "a3"
			: i == 4 ? "a4"
			: i == 5 ? "a5"
					 : "a6",
			i <= 5 ? 1 : 2
		);
		dm_job_enqueue(v.db, "dyn", i);
	}
	dm_cfg cfg;
	dm_cfg_defaults(&cfg);
	cfg.family_cap = 2;
	dm_job j1 = {0}, j2 = {0}, j3 = {0}, j4 = {0};
	snprintf(j1.owner, sizeof j1.owner, "d1");
	snprintf(j2.owner, sizeof j2.owner, "d2");
	snprintf(j3.owner, sizeof j3.owner, "d3");
	snprintf(j4.owner, sizeof j4.owner, "d4");
	CHECK(dm_claim_dyn(v.s, v.db, &cfg, &j1) == 1 && j1.ref == 1);
	CHECK(dm_claim_dyn(v.s, v.db, &cfg, &j2) == 1 && j2.ref == 2);
	CHECK(dm_claim_dyn(v.s, v.db, &cfg, &j3) == 1 && j3.ref == 6);
	CHECK(dm_claim_dyn(v.s, v.db, &cfg, &j4) == 0);
	dm_lease_done(v.db, "jobs", j1.id, "d1", "done");
	CHECK(dm_claim_dyn(v.s, v.db, &cfg, &j4) == 0);
	cfg.family_cap = 3;
	CHECK(dm_claim_dyn(v.s, v.db, &cfg, &j4) == 1 && j4.ref == 3);
	// running jobs may still fail, so only finished runs close a family
	CHECK(dm_dyn_discard_capped(v.db, 3) == 0);
	dm_lease_done(v.db, "jobs", j2.id, "d2", "done");
	dm_lease_done(v.db, "jobs", j4.id, "d4", "done");
	CHECK(dm_dyn_discard_capped(v.db, 3) == 2);
	CHECK(
		dm_db_i64(
			v.db, 0,
			"SELECT count(*) FROM jobs WHERE stage='dyn' AND status='discarded' AND"
			" error='family cap 3 reached' AND ref IN (4,5)",
			""
		) == 2
	);
	CHECK(
		dm_db_i64(
			v.db, 0, "SELECT count(*) FROM jobs WHERE stage='dyn' AND status='pending'", ""
		) == 0
	);
	teardown(&v);
}

static void test_default_stages_with_stubs(void) {
	env v;
	setup(&v);
	dm_sched_register_defaults(v.s);
	dm_source src;
	memset(&src, 0, sizeof src);
	snprintf(src.id, sizeof src.id, "s1");
	snprintf(src.kind, sizeof src.kind, "url-list");
	snprintf(src.domain, sizeof src.domain, "images");
	src.tier = 1;
	src.expect = 10;
	dm_kv kv[2] = {{"file", "urls.txt"}, {"note", "a=b"}};
	src.kv = kv;
	src.nkv = 2;
	char* json = dm_source_to_json(&src, 12345);
	dm_source_h h;
	int64_t mb = 0;
	CHECK(dm_source_load(json, &h, &mb) == DM_OK && mb == 12345 && !strcmp(h.src.id, "s1"));
	CHECK(
		h.src.tier == 1 && h.src.expect == 10 && h.src.nkv == 2 &&
		!strcmp(h.src.kv[0].key, "file") && !strcmp(h.src.kv[1].val, "a=b")
	);
	dm_source_h_free(&h);
	CHECK(dm_source_load("not json", &h, NULL) == DM_EINVAL);
	dm_db_run(
		v.db, "INSERT INTO sources(id, kind, tier, spec) VALUES('s1', 'url-list', 1, ?)", "s", json
	);
	free(json);

	char path[700], sha[65];
	dm_sha256_hex("x", 1, sha);
	dm_bin_path(path, sizeof path, sha);
	char dir[700];
	snprintf(dir, sizeof dir, "%s/bin/%.2s", dm_spool_root(), sha);
	dm_mkdir_p(dir, NULL);
	put_file(path, "x");
	dm_db_run(
		v.db, "INSERT INTO binaries(id, sha256, size, path) VALUES(1, ?, 1, ?)", "ss", sha, path
	);
	dm_job_enqueue(v.db, "static", 1);
	dm_job_enqueue(v.db, "static", 2);
	drive(&v);
	dm_error se;
	dm_static* probe = NULL;
	int stubbed = dm_static_analyze((const uint8_t*) "x", 1, &probe, &se) == DM_ENOTSUP;
	if (stubbed) {
		CHECK(dm_sched_not_built(v.s, "resolve") && dm_sched_not_built(v.s, "static"));
		CHECK(
			dm_db_i64(
				v.db, 0, "SELECT status='pending' AND attempts=0 FROM sources WHERE id='s1'", ""
			) == 1
		);
		CHECK(
			dm_db_i64(
				v.db, 0, "SELECT count(*) FROM jobs WHERE stage='static' AND status='pending'", ""
			) >= 1
		);
	}
	else {
		// the real static stage records a malformed module instead of dropping it
		dm_static_free(probe);
		CHECK(!dm_sched_not_built(v.s, "static"));
		CHECK(
			dm_db_i64(
				v.db, 0,
				"SELECT count(*) FROM binaries WHERE id=1 AND parse_ok=0 AND status='done'", ""
			) == 1
		);
		dm_cfg fc;
		dm_cfg_defaults(&fc);
		dm_shard_flush(v.db, &fc, 1, 1); // the record sits in the process-wide shard buffer
	}
	// binary 2 does not exist: that job fails with a clear message once static is allowed to run
	teardown(&v);
}

static int unzstd_all(const char* path, dm_buf* out) {
	dm_buf raw = {0};
	if (dm_read_file(path, &raw, 0, NULL)) return -1;
	size_t pos = 0;
	while (pos < raw.n) {
		size_t fs = ZSTD_findFrameCompressedSize(raw.p + pos, raw.n - pos);
		unsigned long long cs = ZSTD_getFrameContentSize(raw.p + pos, fs);
		if (ZSTD_isError(fs) || cs == ZSTD_CONTENTSIZE_ERROR || cs == ZSTD_CONTENTSIZE_UNKNOWN)
			return -1;
		uint8_t* tmp = malloc(cs ? cs : 1);
		size_t got = ZSTD_decompress(tmp, cs, raw.p + pos, fs);
		if (ZSTD_isError(got)) return -1;
		dm_buf_put(out, tmp, got);
		free(tmp);
		pos += fs;
	}
	dm_buf_free(&raw);
	return 0;
}

static void test_shards(void) {
	env v;
	setup(&v);
	dm_cfg cfg;
	dm_cfg_defaults(&cfg);
	cfg.shard_age = 3600;
	cfg.shard_target = 1 << 30;
	for (int i = 1; i <= 3; i++) dm_job_enqueue(v.db, "static", i);
	int64_t ids[3];
	for (int i = 0; i < 3; i++) {
		CHECK(dm_lease_claim(v.db, "jobs", "pending", "stage='static'", "own1", 600, &ids[i]) == 1);
		char line[64];
		snprintf(line, sizeof line, "{\"n\":%d}\n", i);
		dm_ack ack = {"jobs", ids[i], "own1"};
		CHECK(dm_shard_put("static", line, strlen(line), 1, &ack) == DM_OK);
	}
	CHECK(dm_shard_buffered() > 0);
	CHECK(dm_shard_put("nope", "x", 1, 0, NULL) == DM_EINVAL);
	CHECK(status_count(&v, "static", "running") == 3);
	CHECK(dm_shard_flush(v.db, &cfg, 1, 0) == DM_OK);
	CHECK(dm_shard_buffered() == 0 && status_count(&v, "static", "done") == 3);
	CHECK(
		dm_db_i64(v.db, 0, "SELECT status='open' AND rows=3 FROM shards WHERE kind='static'", "") ==
		1
	);
	char key[300];
	dm_db_str(v.db, key, sizeof key, "SELECT r2_key FROM shards WHERE kind='static'", "");
	CHECK(!strcmp(key, "derived/v1/runs/1/static/shard-000001.ndjson.zst"));

	dm_shard_put("static", "{\"n\":3}\n", 8, 1, NULL);
	dm_shard_flush(v.db, &cfg, 1, 0);
	CHECK(dm_db_i64(v.db, 0, "SELECT rows FROM shards WHERE kind='static'", "") == 4);
	CHECK(dm_shard_flush(v.db, &cfg, 1, 1) == DM_OK);
	CHECK(dm_db_i64(v.db, 0, "SELECT status='sealed' FROM shards WHERE kind='static'", "") == 1);
	char path[700];
	dm_db_str(v.db, path, sizeof path, "SELECT path FROM shards WHERE kind='static'", "");
	CHECK(exists(path) && !strstr(path, ".part"));
	CHECK(
		dm_db_i64(
			v.db, 0, "SELECT count(*) FROM spool_files WHERE path=? AND owner_kind='shard'", "s",
			path
		) == 1
	);
	dm_buf all = {0};
	CHECK(
		unzstd_all(path, &all) == 0 &&
		!strcmp((char*) all.p, "{\"n\":0}\n{\"n\":1}\n{\"n\":2}\n{\"n\":3}\n")
	);
	dm_buf_free(&all);

	// rows get their header as the first frame
	dm_shard_put("rows", "1\t2\n", 4, 1, NULL);
	dm_shard_flush(v.db, &cfg, 1, 1);
	dm_db_str(v.db, path, sizeof path, "SELECT path FROM shards WHERE kind='rows'", "");
	CHECK(
		unzstd_all(path, &all) == 0 && !strncmp((char*) all.p, "bin_id\tsnap_id\tpage", 19) &&
		strstr((char*) all.p, "\n1\t2\n")
	);
	dm_buf_free(&all);

	// the next shard of a kind gets the next sequence number
	dm_shard_put("static", "{}\n", 3, 1, NULL);
	dm_shard_flush(v.db, &cfg, 1, 0);
	CHECK(dm_db_i64(v.db, 0, "SELECT max(seq) FROM shards WHERE kind='static'", "") == 2);

	// size trigger
	cfg.shard_target = 10;
	dm_shard_put("static", "{\"big\":\"0123456789\"}\n", 21, 1, NULL);
	dm_shard_flush(v.db, &cfg, 1, 0);
	CHECK(
		dm_db_i64(
			v.db, 0, "SELECT count(*) FROM shards WHERE kind='static' AND status='sealed'", ""
		) == 2
	);

	// age trigger
	cfg.shard_target = 1 << 30;
	cfg.shard_age = 0;
	dm_shard_put("codegen", "{}\n", 3, 1, NULL);
	dm_shard_flush(v.db, &cfg, 1, 0);
	CHECK(dm_db_i64(v.db, 0, "SELECT status='sealed' FROM shards WHERE kind='codegen'", "") == 1);

	// recovery seals an open shard as it is
	cfg.shard_age = 3600;
	dm_shard_put("dyn", "{\"d\":1}\n", 8, 1, NULL);
	dm_shard_flush(v.db, &cfg, 1, 0);
	CHECK(dm_db_i64(v.db, 0, "SELECT status='open' FROM shards WHERE kind='dyn'", "") == 1);
	CHECK(dm_shard_recover(v.db) == DM_OK);
	CHECK(dm_db_i64(v.db, 0, "SELECT status='sealed' FROM shards WHERE kind='dyn'", "") == 1);
	dm_db_str(v.db, path, sizeof path, "SELECT path FROM shards WHERE kind='dyn'", "");
	CHECK(exists(path));

	// a sealed side file gets a row with the given key
	char side[700];
	dm_error e;
	snprintf(side, sizeof side, "%s/out/README-v1.md", dm_spool_root());
	put_file(side, "hello");
	CHECK(dm_shard_add_file(v.db, "readme", 1, side, "derived/v1/README.md", &e) == DM_OK);
	CHECK(
		dm_db_i64(
			v.db, 0,
			"SELECT status='sealed' AND bytes=5 AND r2_key='derived/v1/README.md' AND run=1 FROM "
			"shards WHERE kind='readme'",
			""
		) == 1
	);

	// packs need pack.c: with the stub the call reports not built and leaves nothing open
	int64_t sid;
	uint64_t off, clen;
	int prc =
		dm_pack_put(v.db, &cfg, 1, "bin", "x", (const uint8_t*) "x", 1, "", &sid, &off, &clen, &e);
	CHECK(prc == DM_ENOTSUP || prc == DM_OK);
	if (prc == DM_OK) CHECK(dm_pack_tick(v.db, &cfg, 1) == DM_OK); // the real pack stage opened one
	CHECK(
		dm_pack_put(
			v.db, &cfg, 1, "bogus", "x", (const uint8_t*) "x", 1, "", &sid, &off, &clen, &e
		) == DM_EINVAL
	);
	CHECK(dm_pack_tick(v.db, &cfg, 1) == DM_OK);
	// a pack file left without its row is skipped, not reopened
	if (prc == DM_OK) {
		char orphan[700];
		snprintf(orphan, sizeof orphan, "%s/out/snap-1-pack-000001.zst", dm_spool_root());
		put_file(orphan, "left from a lost row");
		CHECK(
			dm_pack_put(
				v.db, &cfg, 1, "snap", "snap-9", (const uint8_t*) "core", 4, "", &sid, &off, &clen,
				&e
			) == DM_OK
		);
		CHECK(
			dm_db_i64(v.db, 0, "SELECT seq FROM shards WHERE kind='snap' AND id=?", "l", sid) == 2
		);
		CHECK(dm_pack_tick(v.db, &cfg, 1) == DM_OK);
	}

	// an open bin pack that never sealed sends its binaries back to the store stage
	dm_db_run(
		v.db, "INSERT INTO shards(id, kind, path, status) VALUES(77, 'bin', '/x', 'open')", ""
	);
	dm_db_run(v.db, "INSERT INTO binaries(id, sha256, pack) VALUES(500, 'zz500', 77)", "");
	dm_job_enqueue(v.db, "store", 500);
	dm_db_run(v.db, "UPDATE jobs SET status='done' WHERE stage='store'", "");
	dm_shard_recover(v.db);
	CHECK(dm_db_i64(v.db, 0, "SELECT status='abandoned' FROM shards WHERE id=77", "") == 1);
	CHECK(dm_db_i64(v.db, 0, "SELECT pack IS NULL FROM binaries WHERE id=500", "") == 1);
	CHECK(
		dm_db_i64(
			v.db, 0, "SELECT status='pending' FROM jobs WHERE stage='store' AND ref=500", ""
		) == 1
	);
	teardown(&v);
}

static int64_t reg(env* v, const char* rel, const char* kind, int64_t owner) {
	char p[800];
	dm_error e;
	snprintf(p, sizeof p, "%s/%s", dm_spool_root(), rel);
	put_file(p, "content");
	if (dm_spool_register(v->db, p, kind, owner, &e)) fprintf(stderr, "reg: %s\n", e.msg);
	return 0;
}

static int64_t covered(env* v, const char* rel) {
	char p[800];
	snprintf(p, sizeof p, "%s/%s", dm_spool_root(), rel);
	return dm_db_i64(v->db, -1, "SELECT uploaded FROM spool_files WHERE path=?", "s", p);
}

// a snapshot whose pack is sealed locally but not uploaded is covered once its frame reads back
// byte for byte; a mismatching file and a pack still open stay uncovered
static void test_cover_local(void) {
	env v;
	setup(&v);
	const char good[] = "snapshot bytes that the pack holds";
	char packp[800], snapa[800], snapb[800];
	snprintf(packp, sizeof packp, "%s/out/snap-pack-1.zst", dm_spool_root());
	snprintf(snapa, sizeof snapa, "%s/snap/a.core", dm_spool_root());
	snprintf(snapb, sizeof snapb, "%s/snap/b.core", dm_spool_root());
	char frame[256];
	size_t fl = ZSTD_compress(frame, sizeof frame, good, sizeof good - 1, 3);
	CHECK(!ZSTD_isError(fl));
	uint8_t pack[300];
	memset(pack, 0x5a, 16);
	memcpy(pack + 16, frame, fl);
	char dir[800];
	snprintf(dir, sizeof dir, "%s/out", dm_spool_root());
	dm_error e;
	CHECK(dm_mkdir_p(dir, &e) == DM_OK && dm_write_file(packp, pack, 16 + fl, &e) == DM_OK);
	// a sealed pack has no md5 yet, as in production
	dm_db_run(
		v.db,
		"INSERT INTO shards(id, kind, status, r2_key, md5, path) VALUES(7, 'snap', 'sealed',"
		" 'derived/v1/runs/1/snap/pack-000007.zst', NULL, ?)",
		"s", packp
	);
	dm_db_run(
		v.db,
		"INSERT INTO shards(id, kind, status, r2_key, md5, path) VALUES(8, 'snap', 'open',"
		" 'derived/v1/runs/1/snap/pack-000008.zst', 'md5eight', ?)",
		"s", packp
	);
	dm_db_run(v.db, "INSERT INTO binaries(id, sha256) VALUES(5, 'b5')", "");
	dm_db_run(
		v.db,
		"INSERT INTO snapshots(id, binary, pack, pack_off, pack_clen) VALUES(21, 5, 7, 16, ?),"
		" (22, 5, 7, 16, ?), (23, 5, 8, 16, ?)",
		"lll", (int64_t) fl, (int64_t) fl, (int64_t) fl
	);
	put_file(snapa, good);
	put_file(snapb, "a different snapshot of the same len");
	char snapc[800];
	snprintf(snapc, sizeof snapc, "%s/snap/c.core", dm_spool_root());
	put_file(snapc, good);
	CHECK(dm_spool_register(v.db, snapa, "snapshot", 21, &e) == DM_OK);
	CHECK(dm_spool_register(v.db, snapb, "snapshot", 22, &e) == DM_OK);
	CHECK(dm_spool_register(v.db, snapc, "snapshot", 23, &e) == DM_OK);
	dm_job_enqueue(v.db, "snappack", 21);
	CHECK(dm_cover_local(v.db, COVER_LOCAL_BUDGET) == 0);
	dm_db_run(v.db, "UPDATE jobs SET status='done'", "");
	CHECK(dm_cover_local(v.db, COVER_LOCAL_BUDGET) == 1);
	char key[300];
	dm_db_str(v.db, key, sizeof key, "SELECT r2_key FROM spool_files WHERE path=?", "s", snapa);
	CHECK(!strcmp(key, "local:derived/v1/runs/1/snap/pack-000007.zst"));
	char md5[40];
	dm_db_str(v.db, md5, sizeof md5, "SELECT md5 FROM spool_files WHERE path=?", "s", snapa);
	CHECK(!strcmp(md5, "local-verified"));
	CHECK(dm_db_i64(v.db, -1, "SELECT uploaded FROM spool_files WHERE path=?", "s", snapb) == 0);
	CHECK(dm_db_i64(v.db, -1, "SELECT uploaded FROM spool_files WHERE path=?", "s", snapc) == 0);
	// a zero budget verifies nothing
	dm_db_run(v.db, "UPDATE spool_files SET uploaded=0 WHERE path=?", "s", snapa);
	CHECK(dm_cover_local(v.db, 0) == 0);
	teardown(&v);
}

static void test_cover_and_reap(void) {
	env v;
	setup(&v);
	dm_error e;
	dm_db_run(
		v.db,
		"INSERT INTO shards(id, kind, status, r2_key, md5) VALUES(1, 'bin', 'uploaded', "
		"'derived/v1/bin/pack-000001.zst', 'md5one')",
		""
	);
	dm_db_run(
		v.db,
		"INSERT INTO shards(id, kind, status, r2_key, md5) VALUES(2, 'bin', 'sealed', "
		"'derived/v1/bin/pack-000002.zst', NULL)",
		""
	);
	dm_db_run(
		v.db,
		"INSERT INTO binaries(id, sha256, pack) VALUES(1, 'b1', 1), (2, 'b2', 2), (3, 'b3', NULL)",
		""
	);
	reg(&v, "bin/b1.wasm", "binary", 1);
	reg(&v, "bin/b2.wasm", "binary", 2);
	reg(&v, "bin/b3.wasm", "binary", 3);
	dm_job_enqueue(v.db, "static", 1);
	dm_cover_pass(v.db);
	CHECK(covered(&v, "bin/b1.wasm") == 0);
	dm_db_run(v.db, "UPDATE jobs SET status='done'", "");
	dm_cover_pass(v.db);
	CHECK(
		covered(&v, "bin/b1.wasm") == 1 && covered(&v, "bin/b2.wasm") == 0 &&
		covered(&v, "bin/b3.wasm") == 0
	);
	char key[200], md5[40];
	char p1[800];
	snprintf(p1, sizeof p1, "%s/bin/b1.wasm", dm_spool_root());
	dm_db_str(v.db, key, sizeof key, "SELECT r2_key FROM spool_files WHERE path=?", "s", p1);
	dm_db_str(v.db, md5, sizeof md5, "SELECT md5 FROM spool_files WHERE path=?", "s", p1);
	CHECK(!strcmp(key, "derived/v1/bin/pack-000001.zst") && !strcmp(md5, "md5one"));
	dm_job_enqueue(v.db, "price", 11);
	dm_db_run(v.db, "INSERT INTO snapshots(id, binary) VALUES(11, 1)", "");
	reg(&v, "bin/b1again.wasm", "binary", 1);
	dm_cover_pass(v.db);
	CHECK(covered(&v, "bin/b1again.wasm") == 0);

	// items: artifact and tmp files wait for the extract job and every derived binary's pack
	dm_db_run(v.db, "INSERT INTO binary_sources(binary, item) VALUES(1, 9), (2, 9), (1, 8)", "");
	reg(&v, "fetch/art9.bin", "item", 9);
	reg(&v, "fetch/art8.bin", "item", 8);
	reg(&v, "fetch/art7.bin", "item", 7);
	dm_job_enqueue(v.db, "extract", 9);
	dm_job_enqueue(v.db, "extract", 8);
	dm_job_enqueue(v.db, "extract", 7);
	dm_db_run(v.db, "UPDATE jobs SET status='done' WHERE stage='extract' AND ref IN (9, 8)", "");
	dm_cover_pass(v.db);
	CHECK(covered(&v, "fetch/art9.bin") == 0 && covered(&v, "fetch/art8.bin") == 1);
	CHECK(covered(&v, "fetch/art7.bin") == 0);
	dm_db_run(v.db, "UPDATE shards SET status='uploaded', md5='md5two' WHERE id=2", "");
	dm_cover_pass(v.db);
	CHECK(covered(&v, "fetch/art9.bin") == 1);

	// snapshots: packed, uploaded, priced, and no child still pending
	dm_db_run(v.db, "UPDATE jobs SET status='done' WHERE stage='price'", "");
	dm_db_run(v.db, "INSERT INTO snapshots(id, binary, parent, pack) VALUES(12, 1, 11, 1)", "");
	dm_db_run(v.db, "UPDATE snapshots SET pack=1 WHERE id=11", "");
	dm_job_enqueue(v.db, "price", 12);
	reg(&v, "snap/s11.core", "snapshot", 11);
	dm_cover_pass(v.db);
	CHECK(covered(&v, "snap/s11.core") == 0);
	dm_db_run(v.db, "UPDATE jobs SET status='done' WHERE stage='price' AND ref=12", "");
	dm_cover_pass(v.db);
	CHECK(covered(&v, "snap/s11.core") == 1);

	// the covered binary file can now go; the uncovered one stays
	dm_set_put(v.db, "reap_mode", "on", &e);
	dm_reap_stats st;
	CHECK(dm_reap_pass(v.db, 0, &st, &e) == DM_OK && st.unlinked >= 3);
	char b1[800], b3[800];
	snprintf(b1, sizeof b1, "%s/bin/b1.wasm", dm_spool_root());
	snprintf(b3, sizeof b3, "%s/bin/b3.wasm", dm_spool_root());
	CHECK(!exists(b1) && exists(b3));
	teardown(&v);
}

int main(void) {
	char r[600];
	make_root(r, sizeof r);
	char dir[700];
	snprintf(dir, sizeof dir, "%s/logs", r);
	dm_log_init(dir);
	test_caps();
	test_upload_parallel();
	test_m13_parallel();
	test_own_rate();
	test_starvation();
	test_failure_and_retry();
	test_discard();
	test_failure_during_stop();
	test_not_built_and_flags();
	test_deferred_release_renew();
	test_dyn_family_cap();
	test_default_stages_with_stubs();
	test_shards();
	test_cover_and_reap();
	test_cover_local();
	test_exit_code();
	return t_done("test_sched");
}
