#include "../../src/control/ctl.h"
#include "../../src/core/db.h"
#include "../../src/core/log.h"
#include "../../src/pipeline/stage.h"
#include "../../vendor/cjson/cJSON.h"
#include "core_test.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>

static char root[600];
static dm_db* db;

// runs a command with stdout and stderr captured; the text is malloc'd
static char* cmd(int argc, char** argv, int* rc) {
	char tmp[700];
	snprintf(tmp, sizeof tmp, "%s/cap.txt", root);
	fflush(stdout);
	fflush(stderr);
	int so = dup(1), se = dup(2);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	dup2(fd, 1);
	dup2(fd, 2);
	close(fd);
	*rc = dm_ctl_main(argc, argv);
	fflush(stdout);
	fflush(stderr);
	dup2(so, 1);
	dup2(se, 2);
	close(so);
	close(se);
	dm_buf b = {0};
	dm_read_file(tmp, &b, 0, NULL);
	if (!b.p) dm_buf_put(&b, "", 0);
	return (char*) b.p;
}

#define RUN(rc, ...)                                                                               \
	({                                                                                             \
		char* a_[] = {__VA_ARGS__};                                                                \
		cmd((int) (sizeof a_ / sizeof a_[0]), a_, &(rc));                                          \
	})

static int64_t ctl(const char* k) {
	return dm_ctl_i64(db, k, -1);
}

static void test_settings(void) {
	int rc;
	char* o = RUN(rc, "set", "cpu_slots=4", "net_rate=2M");
	CHECK(rc == 0 && strstr(o, "cpu_slots = 4") && strstr(o, "net_rate = 2M"));
	free(o);
	o = RUN(rc, "get", "cpu_slots");
	CHECK(rc == 0 && strstr(o, "4") && strstr(o, "(changed)"));
	free(o);
	o = RUN(rc, "get");
	CHECK(rc == 0 && strstr(o, "reap_mode") && strstr(o, "dry") && strstr(o, "family_cap"));
	free(o);
	o = RUN(rc, "set", "cpu_slots=0");
	CHECK(rc == 1 && strstr(o, "out of range"));
	free(o);
	o = RUN(rc, "set", "bogus=1");
	CHECK(rc == 1 && strstr(o, "unknown setting"));
	free(o);
	o = RUN(rc, "set", "novalue");
	CHECK(rc == 1 && strstr(o, "key=value"));
	free(o);
	o = RUN(rc, "get", "nonsense");
	CHECK(rc == 1);
	free(o);
	o = RUN(rc, "set", "reap_mode=on");
	free(o);
	o = RUN(rc, "set", "reap_mode=dry");
	free(o);
}

static void test_pause(void) {
	int rc;
	char* o = RUN(rc, "pause", "fetch", "static");
	CHECK(rc == 0 && ctl("pause:fetch") == 1 && ctl("pause:static") == 1);
	free(o);
	o = RUN(rc, "pause", "bogus");
	CHECK(rc == 1 && strstr(o, "unknown stage") && ctl("pause:bogus") == -1);
	free(o);
	o = RUN(rc, "resume", "static");
	CHECK(rc == 0 && ctl("pause:static") == -1 && ctl("pause:fetch") == 1);
	free(o);
	o = RUN(rc, "pause");
	CHECK(rc == 0 && ctl("pause:all") == 1 && strstr(o, "all stages"));
	free(o);
	o = RUN(rc, "pause", "discovery");
	CHECK(rc == 0 && ctl("pause:discovery") == 1);
	free(o);
	o = RUN(rc, "resume");
	CHECK(
		rc == 0 && ctl("pause:all") == -1 && ctl("pause:fetch") == -1 &&
		ctl("pause:discovery") == -1
	);
	free(o);
	o = RUN(rc, "stop", "--now");
	CHECK(rc == 0 && strstr(o, "not running") && ctl("stop") == -1);
	free(o);
}

static void seed(void) {
	dm_db_run(db, "INSERT INTO runs(id, label, started) VALUES(1, 'first', 1)", "");
	dm_ctl_put(db, "run", "1");
	dm_db_run(
		db,
		"INSERT INTO sources(id, kind, domain, tier, expect, status, spec) VALUES"
		"('s1', 'url-list', 'images', 1, 100, 'done', '{}'), ('s2', 'npm', 'runtimes', 1, 50, "
		"'pending', '{}')",
		""
	);
	dm_db_run(
		db,
		"INSERT INTO items(id, source, url, status, error) VALUES"
		"(1, 's1', 'u1', 'failed', 'connection reset'), (2, 's2', 'u2', 'failed', 'tls handshake'),"
		"(3, 's1', 'u3', 'done', NULL), (4, 's1', 'u4', 'pending', NULL), (5, 's1', 'u5', "
		"'pending', NULL)",
		""
	);
	dm_db_run(
		db,
		"INSERT INTO binaries(id, sha256, size, first_item, domain, toolchain, runnable, family, "
		"near_dup_of, split, parse_ok, validation)"
		" VALUES (1, 'aaa', 10, 1, 'images', 'rust', 1, 1, NULL, 0, 1, 0), (2, 'bbb', 20, 2, "
		"'runtimes', 'emscripten', 0, 2, NULL, 1, 1, 0),"
		" (3, 'ccc', 30, 3, 'images', 'rust', 1, 1, 1, 0, 1, 0), (4, 'ddd', 40, 3, 'mixed', 'go', "
		"0, 3, NULL, 2, 1, 0),"
		" (5, 'eee', 50, 3, 'mixed', NULL, 0, NULL, NULL, 0, 0, 1)",
		""
	);
	dm_db_run(
		db,
		"INSERT INTO families(id, root_binary, size, split) VALUES (1, 1, 2, 0), (2, 2, 1, 1), (3, "
		"4, 1, 2)",
		""
	);
	dm_db_run(db, "INSERT INTO snapshots(id, binary) VALUES (1, 1), (2, 2)", "");
	dm_db_run(
		db,
		"INSERT INTO jobs(stage, ref, status, error) VALUES"
		"('static', 1, 'failed', 'parse error at 5'), ('static', 2, 'failed', 'parse error at 7'),"
		"('extract', 1, 'failed', 'zip bomb'), ('price', 1, 'failed', 'oom'), ('price', 2, 'done', "
		"NULL),"
		"('static', 3, 'done', NULL), ('dyn', 1, 'pending', NULL)",
		""
	);
	dm_db_run(
		db,
		"INSERT INTO bstat VALUES (1, 100, 60, 20, 30, 1000, 900, 100, 5000, 'command', 1),"
		" (2, 50, 25, 10, 20, 500, 400, 100, 2000, 'none', 0), (3, 100, 60, 20, 30, 1000, 900, "
		"100, 5000, 'command', 1),"
		" (4, 10, 5, 3, 4, 100, 100, 0, 300, 'none', 0)",
		""
	);
}

static void test_status_progress(void) {
	int rc;
	char* o = RUN(rc, "status", "--json");
	cJSON* j = cJSON_Parse(o);
	CHECK(rc == 0 && j != NULL);
	cJSON* d = cJSON_GetObjectItemCaseSensitive(j, "daemon");
	CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(d, "alive")));
	CHECK(!strcmp(cJSON_GetObjectItemCaseSensitive(d, "state")->valuestring, "never started"));
	cJSON* stages = cJSON_GetObjectItemCaseSensitive(j, "stages");
	CHECK(cJSON_GetArraySize(stages) >= 12);
	int found = 0;
	cJSON* e;
	cJSON_ArrayForEach(e, stages) {
		const char* nm = cJSON_GetObjectItemCaseSensitive(e, "name")->valuestring;
		if (!strcmp(nm, "fetch")) {
			found = 1;
			CHECK(cJSON_GetObjectItemCaseSensitive(e, "pending")->valuedouble == 2);
			CHECK(cJSON_GetObjectItemCaseSensitive(e, "done")->valuedouble == 1);
			CHECK(cJSON_GetObjectItemCaseSensitive(e, "failed")->valuedouble == 2);
			CHECK(cJSON_GetObjectItemCaseSensitive(e, "total_still_growing")->type == cJSON_True);
			CHECK(cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(e, "eta_s")));
		}
	}
	CHECK(found);
	CHECK(
		cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(j, "run"), "id")
			->valuedouble == 1
	);
	cJSON_Delete(j);
	free(o);

	dm_ctl_put(db, "rate:fetch", "10.0");
	o = RUN(rc, "status");
	CHECK(
		rc == 0 && strstr(o, "NOT RUNNING") && strstr(o, "never started") &&
		strstr(o, "governor: no trips")
	);
	CHECK(
		strstr(o, "discovery: no epoch yet") && strstr(o, "reap_mode dry") &&
		strstr(o, "r2: 0 objects")
	);
	CHECK(strstr(o, "fetch") && strstr(o, "(total growing)") && strstr(o, "12m"));
	free(o);

	dm_ctl_put(db, "gov:trips", "net|1|other traffic 5.0 MB/s over 3.0 MB/s\n");
	dm_db_run(
		db, "INSERT INTO discovery(epoch, json) VALUES(3, ?)", "s",
		"{\"evaluated\": 12345, \"last_improvement_at\": 1}"
	);
	dm_ctl_put(db, "pause:upload", "1");
	dm_ctl_put(db, "notbuilt:price", "1");
	o = RUN(rc, "status");
	CHECK(
		strstr(o, "net: other traffic 5.0 MB/s") && strstr(o, "epoch 3") &&
		strstr(o, "evaluated: 12345")
	);
	CHECK(strstr(o, "paused") && strstr(o, "not built yet"));
	free(o);
	dm_ctl_del(db, "pause:upload");
	dm_ctl_del(db, "notbuilt:price");
	dm_ctl_del(db, "gov:trips");

	o = RUN(rc, "progress");
	CHECK(
		rc == 0 && strstr(o, "fetch") && strstr(o, "1 / 5 done, 2 failed") &&
		strstr(o, "resolve") && strstr(o, "upload")
	);
	CHECK(strstr(o, "eta 12m"));
	free(o);

	// top draws the status frames it is asked for, without escape codes when stdout is not a tty
	o = RUN(rc, "top", "--every", "0", "--count", "2");
	CHECK(rc == 0 && strstr(o, "governor:") && strstr(o, "every 0s; j/k") && !strchr(o, '\033'));
	const char* second = o ? strstr(o, "q quits") : NULL;
	CHECK(second && strstr(second + 1, "q quits"));
	free(o);
	o = RUN(rc, "top", "--every", "-1");
	CHECK(rc == 1);
	free(o);
}

static void test_errors(void) {
	int rc;
	char* o = RUN(rc, "errors");
	CHECK(
		rc == 0 && strstr(o, "parse error at 5") && strstr(o, "connection reset") &&
		strstr(o, "zip bomb")
	);
	free(o);
	o = RUN(rc, "errors", "--stage", "static");
	CHECK(strstr(o, "parse error at 5") && strstr(o, "parse error at 7") && !strstr(o, "zip bomb"));
	free(o);
	o = RUN(rc, "errors", "--limit", "1");
	int lines = 0;
	for (char* p = o; *p; p++) lines += *p == '\n';
	CHECK(lines == 1);
	free(o);
}

static int64_t cnt(const char* sql) {
	return dm_db_i64(db, 0, sql, "");
}

static void test_retry_discard_reprocess(void) {
	int rc;
	char* o = RUN(rc, "discard");
	CHECK(rc == 1 && strstr(o, "needs --source"));
	free(o);
	o = RUN(rc, "retry", "--stage", "bogus");
	CHECK(rc == 1);
	free(o);

	o = RUN(rc, "retry", "--stage", "static", "--source", "s1");
	CHECK(
		rc == 0 && cnt("SELECT count(*) FROM jobs WHERE stage='static' AND ref=1 AND "
					   "status='pending' AND attempts=0 AND error IS NULL") == 1
	);
	CHECK(cnt("SELECT count(*) FROM jobs WHERE stage='static' AND ref=2 AND status='failed'") == 1);
	free(o);
	o = RUN(rc, "retry", "--error", "tls");
	CHECK(cnt("SELECT count(*) FROM items WHERE id=2 AND status='pending'") == 1);
	CHECK(cnt("SELECT count(*) FROM items WHERE id=1 AND status='failed'") == 1);
	free(o);
	o = RUN(rc, "retry", "--stage", "price");
	CHECK(cnt("SELECT count(*) FROM jobs WHERE stage='price' AND ref=1 AND status='pending'") == 1);
	free(o);
	o = RUN(rc, "retry", "--sha", "bbb");
	CHECK(
		cnt("SELECT count(*) FROM jobs WHERE stage='static' AND ref=2 AND status='pending'") == 1
	);
	free(o);
	o = RUN(rc, "retry");
	CHECK(
		cnt("SELECT count(*) FROM jobs WHERE status='failed'") == 0 &&
		cnt("SELECT count(*) FROM items WHERE status='failed'") == 0
	);
	free(o);

	o = RUN(rc, "discard", "--sha", "bbb");
	CHECK(
		rc == 0 && strstr(o, "no data was deleted") &&
		cnt("SELECT count(*) FROM jobs WHERE stage='static' AND ref=2 AND status='discarded'") == 1
	);
	CHECK(
		cnt("SELECT count(*) FROM jobs WHERE stage='static' AND ref=1 AND status='pending'") == 1
	);
	free(o);
	o = RUN(rc, "discard", "--source", "s1", "--stage", "fetch");
	CHECK(
		cnt("SELECT count(*) FROM items WHERE source='s1' AND status='discarded'") == 3 &&
		cnt("SELECT count(*) FROM items WHERE status='done'") == 1
	);
	free(o);
	CHECK(cnt("SELECT count(*) FROM binaries") == 5);

	o = RUN(rc, "reprocess");
	CHECK(rc == 1 && strstr(o, "needs --stage"));
	free(o);
	o = RUN(rc, "reprocess", "--stage", "static", "--source", "s1");
	CHECK(
		rc == 0 &&
		cnt("SELECT count(*) FROM jobs WHERE stage='static' AND ref=3 AND status='pending'") == 1
	);
	CHECK(
		cnt("SELECT count(*) FROM jobs WHERE stage='static' AND ref=2 AND status='discarded'") == 1
	);
	free(o);
	o = RUN(rc, "reprocess", "--stage", "fetch");
	CHECK(cnt("SELECT count(*) FROM items WHERE status='pending'") == 5);
	free(o);
	// --ref picks one job, and only on stages whose rows are jobs
	dm_db_run(
		db, "INSERT INTO jobs(stage, ref, status) VALUES('adapt',41,'done'),('adapt',42,'done')", ""
	);
	o = RUN(rc, "reprocess", "--stage", "adapt", "--ref", "42");
	CHECK(
		rc == 0 &&
		cnt("SELECT count(*) FROM jobs WHERE stage='adapt' AND ref=42 AND status='pending'") == 1
	);
	CHECK(cnt("SELECT count(*) FROM jobs WHERE stage='adapt' AND ref=41 AND status='done'") == 1);
	free(o);
	o = RUN(rc, "reprocess", "--stage", "fetch", "--ref", "1");
	CHECK(rc == 1 && cnt("SELECT count(*) FROM items WHERE status='pending'") == 5);
	free(o);
	o = RUN(rc, "reprocess", "--stage", "adapt", "--ref", "0");
	CHECK(rc == 1);
	free(o);
	dm_db_run(db, "DELETE FROM jobs WHERE stage='adapt'", "");

	// dyn reruns inputs without a snapshot; a run with snapshots keeps its row
	dm_db_run(db, "UPDATE jobs SET status='done' WHERE stage='dyn' AND ref=1", "");
	dm_db_run(db, "INSERT INTO jobs(stage, ref, status) VALUES('dyn',2,'done')", "");
	dm_db_run(
		db,
		"INSERT INTO runs_dyn(binary, input, nsnaps) VALUES(1,'help',0),(1,'noargs',2),"
		"(2,'help',0)",
		""
	);
	o = RUN(rc, "reprocess", "--stage", "dyn", "--sha", "aaa");
	CHECK(rc == 0 && strstr(o, "1 dyn runs without a snapshot cleared"));
	CHECK(cnt("SELECT count(*) FROM runs_dyn WHERE binary=1") == 1);
	CHECK(cnt("SELECT count(*) FROM runs_dyn WHERE binary=1 AND nsnaps=2") == 1);
	CHECK(cnt("SELECT count(*) FROM runs_dyn WHERE binary=2") == 1);
	CHECK(cnt("SELECT count(*) FROM jobs WHERE stage='dyn' AND ref=2 AND status='done'") == 1);
	free(o);
	// the report tests below expect no dynamic runs
	dm_db_run(db, "DELETE FROM runs_dyn", "");
	dm_db_run(db, "DELETE FROM jobs WHERE stage='dyn' AND ref=2", "");
}

// a missing parent is relinked to the previous fuel snapshot in the same run directory, else the
// image
static void test_repair_parents(void) {
	dm_db_run(
		db,
		"INSERT INTO snapshots(id, binary, ladder, parent, path) VALUES"
		"(900, 9, 4, 0, 'init:'),"
		"(901, 9, 0, 777001, '/s/snap/1/9-noargs/fuel-20.coredump'),"
		"(902, 9, 0, 777002, '/s/snap/1/9-noargs/fuel-21.coredump'),"
		"(903, 9, 2, 777003, '/s/snap/1/9-noargs/replay.coredump'),"
		"(904, 9, 1, 777004, '/s/snap/1/9-noargs/grow-00.coredump'),"
		"(905, 9, 0, 777005, '/s/snap/1/9-help/fuel-20.coredump'),"
		"(906, 9, 0, 905, '/s/snap/1/9-help/fuel-21.coredump')",
		""
	);
	dm_db_run(db, "INSERT INTO jobs(stage, ref, status) VALUES('price', 777999, 'pending')", "");
	int rc;
	char* o = RUN(rc, "repair-parents");
	CHECK(
		rc == 0 &&
		strstr(o, "5 snapshots with a missing parent, 1 orphan price or snappack jobs; dry run")
	);
	CHECK(cnt("SELECT parent FROM snapshots WHERE id=901") == 777001);
	free(o);
	o = RUN(rc, "repair-parents", "--go");
	CHECK(rc == 0 && strstr(o, "5 snapshots relinked, 1 orphan price or snappack jobs discarded"));
	CHECK(
		cnt(
			"SELECT count(*) FROM jobs WHERE stage='price' AND ref=777999 AND status='discarded'"
		) == 1
	);
	CHECK(cnt("SELECT parent FROM snapshots WHERE id=901") == 900);
	CHECK(cnt("SELECT parent FROM snapshots WHERE id=902") == 901);
	CHECK(cnt("SELECT parent FROM snapshots WHERE id=903") == 902);
	CHECK(cnt("SELECT parent FROM snapshots WHERE id=904") == 900);
	CHECK(cnt("SELECT parent FROM snapshots WHERE id=905") == 900);
	CHECK(cnt("SELECT parent FROM snapshots WHERE id=906") == 905);
	free(o);
	dm_db_run(db, "DELETE FROM snapshots WHERE id BETWEEN 900 AND 906", "");
	dm_db_run(db, "DELETE FROM jobs WHERE ref=777999", "");
}

// night status, skip (until the window that is open or next ends) and resume
static void test_night_cmd(void) {
	int rc;
	char* o = RUN(rc, "night");
	CHECK(rc == 0 && strstr(o, "profile: "));
	free(o);
	o = RUN(rc, "night", "skip");
	CHECK(
		rc == 0 &&
		cnt("SELECT CAST(v AS INTEGER) FROM control WHERE k='night_skip_until'") > dm_now()
	);
	free(o);
	o = RUN(rc, "night", "resume");
	CHECK(rc == 0 && cnt("SELECT count(*) FROM control WHERE k='night_skip_until'") == 0);
	free(o);
	o = RUN(rc, "night", "off");
	CHECK(rc == 0 && strstr(o, "night off"));
	free(o);
	o = RUN(rc, "night", "sometimes");
	CHECK(rc == 1);
	free(o);
}

static void test_corpus_and_import(void) {
	int rc;
	// the real corpus parser is linked, so a missing file is an error and not "not built yet"
	char* o = RUN(rc, "corpus", "add", "/nonexistent.yaml");
	CHECK(rc == 1 && o[0] && !strstr(o, "not built yet"));
	free(o);
	o = RUN(rc, "corpus", "check", "/nonexistent.yaml");
	CHECK(rc == 1 && o[0] && !strstr(o, "not built yet"));
	free(o);
	o = RUN(rc, "corpus");
	CHECK(rc == 1 && strstr(o, "usage"));
	free(o);
	o = RUN(rc, "corpus", "list");
	CHECK(rc == 0 && strstr(o, "s1") && strstr(o, "url-list") && strstr(o, "expect    100"));
	free(o);
	o = RUN(rc, "corpus", "disable", "s2");
	CHECK(
		rc == 0 && strstr(o, "disabled") && cnt("SELECT disabled FROM sources WHERE id='s2'") == 1
	);
	CHECK(cnt("SELECT count(*) FROM items WHERE source='s2' AND status='discarded'") == 1);
	free(o);
	o = RUN(rc, "corpus", "disable", "nope");
	CHECK(rc == 1);
	free(o);
	o = RUN(rc, "corpus", "list");
	CHECK(strstr(o, "DISABLED"));
	free(o);

	char src[700], f[800];
	snprintf(src, sizeof src, "%s/import-src.v1", root);
	mkdir(src, 0755);
	snprintf(f, sizeof f, "%s/a.wasm", src);
	FILE* w = fopen(f, "wb");
	fwrite("\0asm\1\0\0\0rest", 1, 12, w);
	fclose(w);
	snprintf(f, sizeof f, "%s/junk.wasm", src);
	put_file(f, "not a module");
	snprintf(f, sizeof f, "%s/notes.txt", src);
	put_file(f, "text");
	snprintf(f, sizeof f, "%s/sub", src);
	mkdir(f, 0755);
	o = RUN(rc, "import", src);
	CHECK(rc == 0 && strstr(o, "imported 1 wasm files") && strstr(o, "1 skipped"));
	free(o);
	snprintf(f, sizeof f, "%s/keep/import/import-src.v1/a.wasm", root);
	CHECK(exists(f));
	snprintf(f, sizeof f, "%s/keep/import/import-src.v1/junk.wasm", root);
	CHECK(!exists(f));
	CHECK(
		cnt("SELECT count(*) FROM sources WHERE id='import-import-src.v1' AND kind='local' AND "
			"grp='validation'") == 1
	);
	char spec[2048];
	dm_db_str(
		db, spec, sizeof spec, "SELECT spec FROM sources WHERE id='import-import-src.v1'", ""
	);
	CHECK(strstr(spec, "\"path\"") && strstr(spec, "keep/import/import-src.v1"));
	o = RUN(rc, "import", src);
	CHECK(rc == 0 && cnt("SELECT count(*) FROM sources WHERE grp='validation'") == 1);
	free(o);
	o = RUN(rc, "import", "/nonexistent-dir");
	CHECK(rc == 1);
	free(o);
	o = RUN(rc, "import");
	CHECK(rc == 1);
	free(o);
}

static void test_report(void) {
	dm_db_run(
		db, "INSERT INTO snap_stats(snapshot, json) VALUES(1, ?)", "s",
		"{\"pages\":10,\"live_pages\":8,\"dead_pages\":2,\"zero_pages\":1,\"raw_bytes\":40960,"
		"\"cost_oracle\":4096,"
		"\"cost_exact\":8192,\"cost_zstd1\":20000,\"cost_zstd1_live\":16000,\"verified\":8,"
		"\"verify_failures\":0,"
		"\"samples_written\":0,\"cost_by_pred\":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0],\"best_count\":[1,"
		"0,0,0,0,0,0,0,0,0,0,0,0,0,9],"
		"\"changed_hist\":[5,0,0,0,0,0,0,0,0,0,0,0,5],\"decode_ns_median\":[0,0,0,0,0,0,0,0,0,0,0,"
		"0,0,0,0]}"
	);
	dm_db_run(db, "UPDATE snapshots SET pack=NULL WHERE id=1", "");
	int rc;
	char* o = RUN(rc, "report");
	CHECK(rc == 0 && strstr(o, "INTERIM") && strstr(o, "test split is left out"));
	CHECK(strstr(o, "distinct hashes 4"));
	CHECK(
		strstr(o, "distinct-enough 3 (target 100000, not met)") &&
		strstr(o, "families 3 (target 5000, not met)")
	);
	CHECK(
		strstr(o, "executable families 1 (target 500, not met)") &&
		strstr(o, "validation corpus") && strstr(o, "1 binaries")
	);
	CHECK(strstr(o, "audio-video: 0 (missing)") && strstr(o, "images: 2"));
	CHECK(
		strstr(o, "zero share of initial memory, byte-weighted: 0.5800") &&
		strstr(o, "bootstrap over")
	);
	CHECK(strstr(o, "no data yet: no dynamic run has been recorded"));
	CHECK(strstr(o, "M3 oracle bytes / raw bytes: 0.1000"));
	CHECK(strstr(o, "M4 dead share of pages: 0.2000") && strstr(o, "raw 0.900"));
	CHECK(strstr(o, "M2 code charge: 0 codegen records; no data yet"));
	free(o);
	o = RUN(rc, "report", "--frozen", "--full");
	CHECK(strstr(o, "FROZEN TEST SPLIT INCLUDED"));
	free(o);

	dm_db_run(
		db,
		"INSERT INTO runs_dyn(binary, input, determinism, exited, ingress) VALUES(1, 'noargs', 1, "
		"1, 0), (1, 'help', 0, 1, 10)",
		""
	);
	o = RUN(rc, "report");
	CHECK(strstr(o, "2 dynamic runs") && strstr(o, "replay identical 1, differing 1"));
	CHECK(
		strstr(o, "corpus runs below Q3: 1 families, 1 snapshots") &&
		strstr(o, "  oracle 0.1000 (0.1000 to 0.1000)")
	);
	CHECK(strstr(o, "checked adapter runs (Q4 section): no priced snapshots"));
	CHECK(strstr(o, "M8: unchanged 0.500, 2048 or more bytes changed 0.500"));
	free(o);

	// a synthetic module and an adapter run stay out of the M3 headline and land in their own tiers
	const char* st =
		"{\"pages\":2,\"dead_pages\":0,\"raw_bytes\":8192,\"cost_oracle\":%d,\"cost_zstd1\":4096,"
		"\"best_count\":[0,0,0,2,0,0,0,0,0,0,0,0,0,0,0],\"changed_hist\":[0,0,0,0,0,0,0,0,0,0,0,0,"
		"0]}";
	char js[400];
	dm_db_run(
		db,
		"INSERT INTO binaries(id, sha256, domain, family, validation, split) VALUES"
		" (70, 'syn70', 'synthetic', 70, 0, 0), (71, 'ad71', 'images', 71, 0, 0)",
		""
	);
	dm_db_run(
		db,
		"INSERT INTO snapshots(id, binary, ladder, run_dyn, validation) VALUES (70, 70, 0, NULL, "
		"0),"
		" (71, 71, 5, 900, 0), (72, 71, 5, 900, 0)",
		""
	);
	dm_db_run(
		db,
		"INSERT INTO workloads(id, adapter, run_dyn, binary, wfamily) VALUES (90, 'a', 900, 71, "
		"'wf')",
		""
	);
	snprintf(js, sizeof js, st, 8192);
	dm_db_run(db, "INSERT INTO snap_stats(snapshot, json) VALUES(70, ?)", "s", js);
	snprintf(js, sizeof js, st, 2048);
	dm_db_run(db, "INSERT INTO snap_stats(snapshot, json) VALUES(71, ?), (72, ?)", "ss", js, js);
	o = RUN(rc, "report");
	CHECK(
		strstr(o, "sample: 1 snapshots from 1 families") &&
		strstr(
			o, "M3 oracle bytes / raw bytes: 0.1000 (95% bootstrap over families: 0.1000 to 0.1000)"
		)
	);
	CHECK(
		strstr(o, "checked adapter runs (Q4 section): 1 families, 2 snapshots") &&
		strstr(o, "  oracle 0.2500 (0.2500 to 0.2500); zstd-1 0.5000; oracle / zstd-1 0.500")
	);
	CHECK(strstr(o, "  M5: temporal 1.000\n  M8: no parent snapshots"));
	CHECK(strstr(o, "corpus runs below Q3: 1 families, 1 snapshots"));
	CHECK(
		strstr(o, "snapshots with an allocator record: 0 of 3 priced corpus and adapter runs") &&
		strstr(o, "no lab run has finished")
	);
	free(o);
	// the Q4 tier leaves out the test split and the validation group, as the corpus tiers do
	dm_db_run(
		db,
		"INSERT INTO binaries(id, sha256, domain, family, validation, split) VALUES"
		" (73, 'ad73', 'images', 73, 0, 2), (74, 'ad74', 'images', 74, 1, 0)",
		""
	);
	dm_db_run(
		db,
		"INSERT INTO snapshots(id, binary, ladder, run_dyn, validation) VALUES (73, 73, 5, 901, 0),"
		" (74, 74, 5, 902, 1)",
		""
	);
	dm_db_run(
		db,
		"INSERT INTO workloads(id, adapter, run_dyn, binary, wfamily) VALUES (95, 'a', 901, 73, "
		"'wt'),"
		" (96, 'a', 902, 74, 'wp')",
		""
	);
	snprintf(js, sizeof js, st, 2048);
	dm_db_run(db, "INSERT INTO snap_stats(snapshot, json) VALUES(73, ?), (74, ?)", "ss", js, js);
	o = RUN(rc, "report");
	CHECK(strstr(o, "checked adapter runs (Q4 section): 1 families, 2 snapshots"));
	free(o);
	o = RUN(rc, "report", "--frozen");
	CHECK(strstr(o, "checked adapter runs (Q4 section): 2 families, 3 snapshots"));
	free(o);
	dm_db_run(db, "DELETE FROM snap_stats WHERE snapshot IN (73, 74)", "");
	dm_db_run(db, "DELETE FROM snapshots WHERE id IN (73, 74)", "");
	dm_db_run(db, "DELETE FROM workloads WHERE id IN (95, 96)", "");
	dm_db_run(db, "DELETE FROM binaries WHERE id IN (73, 74)", "");
	// M4 splits by allocator and population; M12 pools the lab runs on disk. A third snapshot of
	// the adapter family matches no recognizer, so the family sits under dlmalloc and under none
	dm_db_run(
		db,
		"INSERT INTO snapshots(id, binary, ladder, run_dyn, validation) VALUES (75, 71, 5, 900, 0)",
		""
	);
	snprintf(js, sizeof js, st, 2048);
	dm_db_run(db, "INSERT INTO snap_stats(snapshot, json) VALUES(75, ?)", "s", js);
	dm_db_run(
		db, "UPDATE snap_stats SET json=json_set(json, '$.alloc', json(?)) WHERE snapshot=75", "s",
		"{\"family\":\"none\",\"confidence\":0.1,\"dead_bytes\":0}"
	);
	dm_db_run(
		db,
		"UPDATE snap_stats SET json=json_set(json, '$.alloc', json(?)) WHERE snapshot IN (71, 72)",
		"s", "{\"family\":\"dlmalloc\",\"confidence\":0.95,\"dead_bytes\":4096}"
	);
	dm_db_run(
		db, "UPDATE snap_stats SET json=json_set(json, '$.alloc', json(?)) WHERE snapshot=1", "s",
		"{\"family\":\"none\",\"confidence\":0.1,\"dead_bytes\":0}"
	);
	char lr[800], lp[900];
	snprintf(lr, sizeof lr, "%s/keep/lab/runs", root);
	snprintf(lp, sizeof lp, "%s/1.json", lr);
	const char* run =
		"{\"seed\":1,\"evaluated\":100,\"operators\":[{\"name\":\"planar\",\"planted\":\"w1 x\","
		"\"status\":\"recovered\",\"matched_s\":10},{\"name\":\"xor\",\"planted\":\"w4 "
		"y\",\"status\":\"missed\","
		"\"matched_s\":null}]}";
	CHECK(dm_mkdir_p(lr, NULL) == DM_OK && dm_write_file(lp, run, strlen(run), NULL) == DM_OK);
	o = RUN(rc, "report");
	CHECK(strstr(o, "snapshots with an allocator record: 4 of 4"));
	CHECK(strstr(
		o, "- adapter runs (workload families): 1 families with a record\n  - dlmalloc: recognized "
		   "in 1 of 1"
		   " families with at least one recognized snapshot (1.000); 0.667 of the snapshot bytes; "
		   "median dead share"
		   " 0.5000; D3 recognition rule met\n  - none (no recognizer at 0.9): 1 families with at "
		   "least one"
		   " unrecognized snapshot; 0.333 of the snapshot bytes\n"
	));
	CHECK(strstr(
		o, "- corpus runs (binary families): 1 families with a record\n  - none (no recognizer at "
		   "0.9): 1 families"
		   " with at least one unrecognized snapshot; 1.000 of the snapshot bytes\n"
	));
	CHECK(
		strstr(o, "1 runs (one seed each), 100 programs") &&
		strstr(o, "- planar | w1 x | 1 | 1 | 1 | 0 | 10\n")
	);
	CHECK(strstr(o, "- xor | w4 y | 1 | 0 | 0 | 1 | -\n"));
	CHECK(strstr(
		o, "recall (matched or recovered) 0.500, recovered 0.500 over 2 operator runs; D6 lab gate "
		   "(>= 0.50) met"
	));
	free(o);
	// item 8: two Q4 workloads of one family and one of another give exp(H) = 1.9 by either
	// grouping
	dm_db_run(
		db,
		"INSERT INTO workloads(id, adapter, binary, wfamily, q) VALUES (91, 'b', 71, 'wa', 4),"
		" (92, 'c', 71, 'wa', 4), (93, 'd', 70, 'wb', 4), (94, 'e', 70, 'wc', 2)",
		""
	);
	o = RUN(rc, "report");
	CHECK(
		strstr(o, "## Effective family diversity") && strstr(o, "| effective | largest family |")
	);
	CHECK(strstr(o, "| Q4 workloads (by workload family) | 3 | 2 | 1.9 | 66.7% |"));
	CHECK(strstr(o, "| Q4 workloads (by binary family) | 3 | 2 | 1.9 | 66.7% |"));
	CHECK(strstr(o, "| M13 adapter profiles (by workload family) | 0 | 0 | 0.0 | 0.0% |"));
	free(o);
	dm_db_run(db, "DELETE FROM workloads WHERE id IN (91, 92, 93, 94)", "");
	// M7 pools: one pool with three epochs, one absent; a last rank_corr of .95 keeps restart off
	char pd[800], pf[900];
	snprintf(pd, sizeof pd, "%s/keep/discovery/access", root);
	CHECK(dm_mkdir_p(pd, NULL) == DM_OK);
	static const char* const pfiles[][2] = {
		{"pool.json", "{\"samples\":500,\"train_families\":12,\"promotion_families\":1}"},
		{"last.json", "{\"epoch\":3,\"evaluated\":900,\"elapsed_s\":600,\"share\":30,"
					  "\"rank_corr\":0.95,\"promotable\":0,"
					  "\"reason\":\"report-only below 5 promotion families\"}"},
		{"candidates.json", "{\"promotable\":false,\"candidates\":[{},{}]}"},
		{"epoch-0001.json", "{\"epoch\":1,\"rank_corr\":0.85}"},
		{"epoch-0002.json", "{\"epoch\":2,\"rank_corr\":0.8}"},
		{"epoch-0003.json", "{\"epoch\":3,\"rank_corr\":0.95}"}
	};
	for (size_t i = 0; i < sizeof pfiles / sizeof pfiles[0]; i++) {
		snprintf(pf, sizeof pf, "%s/%s", pd, pfiles[i][0]);
		CHECK(dm_write_file(pf, pfiles[i][1], strlen(pfiles[i][1]), NULL) == DM_OK);
	}
	o = RUN(rc, "report");
	CHECK(strstr(o, "- access: pool of 500 samples, 12 train families, 1 promotion families\n"));
	CHECK(strstr(
		o, "  epoch 3: 900 programs over 600 s, share 30%, rank_corr 0.950, promotable no"
		   " (report-only below 5 promotion families)\n"
	));
	CHECK(strstr(o, "  candidates: 2, promotable no\n"));
	CHECK(strstr(
		o, "  restart-kernel mode: not needed (rank_corr of the last 3 epochs 0.850,"
		   " 0.800, 0.950;"
	));
	CHECK(strstr(o, "- mutation: no pool built"));
	free(o);
	snprintf(pf, sizeof pf, "%s/epoch-0004.json", pd);
	const char *e4 = "{\"epoch\":4,\"rank_corr\":0.7}", *e3 = "{\"epoch\":3,\"rank_corr\":0.6}";
	CHECK(dm_write_file(pf, e4, strlen(e4), NULL) == DM_OK);
	snprintf(pf, sizeof pf, "%s/epoch-0003.json", pd);
	CHECK(dm_write_file(pf, e3, strlen(e3), NULL) == DM_OK);
	o = RUN(rc, "report");
	CHECK(strstr(
		o, "restart-kernel mode: needed (rank_corr of the last 3 epochs 0.800, 0.600,"
		   " 0.700;"
	));
	free(o);
	unlink(lp);
	dm_db_run(db, "DELETE FROM snap_stats WHERE snapshot IN (70, 71, 72, 75)", "");
	dm_db_run(db, "DELETE FROM snapshots WHERE id IN (70, 71, 72, 75)", "");
	dm_db_run(db, "DELETE FROM workloads WHERE id=90", "");
	dm_db_run(db, "DELETE FROM binaries WHERE id IN (70, 71)", "");
}

static void test_analysis_inputs(void) {
	dm_error e;
	dm_db_run(
		db,
		"INSERT INTO binaries(id, sha256, toolchain, family, validation) VALUES (6, 'fff', 'go', "
		"1, 0)",
		""
	);
	dm_db_run(db, "INSERT INTO snapshots(id, binary) VALUES (3, 5), (4, 4)", "");
	dm_db_run(
		db,
		"INSERT INTO snap_stats(snapshot, json) VALUES (3, "
		"'{\"pages\":1,\"decode_ns_median\":[1,1,1,1,1,1,1,1,1,1,1,1,1,1]}'),"
		" (4, '{\"pages\":2,\"decode_ns_median\":[0,1,2,3,4,5,6,7,8,9,10,11,12,13]}')",
		""
	);
	CHECK(dm_analysis_inputs(db, &e) == DM_OK);
	char p[800];
	snprintf(p, sizeof p, "%s/keep/snap_stats.jsonl", root);
	dm_buf b = {0};
	CHECK(dm_read_file(p, &b, 0, &e) == DM_OK);
	int lines = 0;
	for (size_t i = 0; i < b.n; i++) lines += b.p[i] == '\n';
	CHECK(lines == 2);
	char* l = strstr((char*) b.p, "\"snap\":4");
	CHECK(
		l && strstr(l, "\"bin_id\":4") && strstr(l, "\"family\":3") && strstr(l, "\"split\":2") &&
		strstr(l, "\"decode_ns_median\":[0,1,2,3,4,5,6,7,8,9,10,11,12,13]") &&
		strstr(l, "\"stats\":{\"pages\":2")
	);
	CHECK(!strstr((char*) b.p, "\"snap\":3"));
	dm_buf_free(&b);
	snprintf(p, sizeof p, "%s/keep/groups.tsv", root);
	CHECK(dm_read_file(p, &b, 0, &e) == DM_OK);
	CHECK(!strcmp((char*) b.p, "1\trust\n2\temscripten\n3\tgo\n"));
	dm_buf_free(&b);
}

static void test_reap_tail_selftest_archive(void) {
	int rc;
	char p[800];
	dm_error e;
	snprintf(p, sizeof p, "%s/bin/reapme", dm_spool_root());
	put_file(p, "x");
	dm_spool_register(db, p, "binary", 1, &e);
	dm_spool_mark_uploaded(db, p, "derived/v1/bin/pack-000009.zst", "md5x", &e);
	dm_log(DM_LOG_INFO, "first engine log line");
	char* o = RUN(rc, "reap", "--dry-run");
	CHECK(
		rc == 0 && strstr(o, "dry run") && strstr(o, "would unlink") && strstr(o, "reap-plan-") &&
		strstr(o, "reapme") && exists(p)
	);
	free(o);
	o = RUN(rc, "reap");
	CHECK(rc == 0 && strstr(o, "reap_mode dry") && exists(p));
	free(o);

	o = RUN(rc, "tail", "5");
	CHECK(rc == 0);
	free(o);
	dm_log(DM_LOG_INFO, "tail marker line");
	o = RUN(rc, "tail", "3");
	CHECK(rc == 0 && strstr(o, "tail marker line"));
	free(o);

	o = RUN(rc, "selftest");
	CHECK(
		rc == 0 && strstr(o, "PASS sha256 of abc") && strstr(o, "PASS safe_unlink refuses") &&
		strstr(o, "selftest passed") && strstr(o, "SKIP")
	);
	free(o);

	o = RUN(rc, "r2", "check");
	CHECK(rc == 1 && strstr(o, "credentials") && strstr(o, "CLOUDFLARE_ACCOUNT_ID"));
	free(o);

	o = RUN(rc, "new-run");
	CHECK(rc == 1);
	free(o);
	o = RUN(rc, "new-run", "--label", "second");
	CHECK(rc == 0 && strstr(o, "run 2 (second) started") && ctl("run") == 2);
	free(o);

	dm_db_run(db, "INSERT INTO events(at, level, msg) VALUES(1, 'info', ?)", "s", root);
	o = RUN(rc, "archive", "--label", "final");
	CHECK(rc == 0 && strstr(o, "archive of run 2 queued") && strstr(o, "not running"));
	free(o);
	// the published copy carries no host path
	{
		char cp[1200];
		snprintf(cp, sizeof cp, "%s/reports", root);
		DIR* d = opendir(cp);
		struct dirent* de;
		int clean = 0, seen = 0;
		while (d && (de = readdir(d))) {
			if (de->d_name[0] == '.') continue;
			snprintf(cp, sizeof cp, "%s/reports/%s/engine.db", root, de->d_name);
			dm_db* c = NULL;
			if (access(cp, F_OK) || dm_db_open(cp, &c, &e)) continue;
			seen = 1;
			clean =
				dm_db_i64(
					c, -1, "SELECT count(*) FROM events WHERE instr(msg, ?) > 0", "s", root
				) == 0 &&
				dm_db_i64(c, 0, "SELECT count(*) FROM events WHERE msg='$DERIVED_ROOT'", "") == 1;
			dm_db_close(c);
		}
		if (d) closedir(d);
		CHECK(seen && clean);
	}
	char lab[32];
	dm_db_str(db, lab, sizeof lab, "SELECT label FROM runs WHERE id=2", "");
	CHECK(!strcmp(lab, "final"));
	char v[64];
	CHECK(dm_ctl_get(db, "archive:2", v, sizeof v) == 0 && !strcmp(v, "final"));
	CHECK(cnt("SELECT count(*) FROM shards WHERE kind='report' AND status='sealed'") == 3);
	CHECK(
		cnt("SELECT count(*) FROM shards WHERE kind='state' AND status='sealed' AND r2_key LIKE "
			"'derived/v1/runs/2/state/engine-%.db.zst'") == 1
	);
	CHECK(
		cnt(
			"SELECT count(*) FROM shards WHERE r2_key LIKE 'derived/v1/runs/2/reports/%/interim.md'"
		) == 1
	);
	CHECK(
		cnt(
			"SELECT count(*) FROM spool_files WHERE owner_kind='shard' AND path LIKE '%report-2-%'"
		) == 3
	);

	o = RUN(rc, "bogus");
	CHECK(rc == 1 && strstr(o, "usage"));
	free(o);
	o = RUN(rc, "testjob", "sleep", "3", "1");
	CHECK(rc == 0 && cnt("SELECT count(*) FROM jobs WHERE stage='testsleep'") == 3);
	free(o);
}

// with a daemon alive, pools build queues the request for it; the login user never builds into
// keep/
static void test_pools_queue(void) {
	char p[700];
	snprintf(p, sizeof p, "%s/state/daemon.pid", root);
	int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
	CHECK(fd >= 0 && write(fd, "1", 1) == 1 && flock(fd, LOCK_EX) == 0);
	int rc;
	char* o = RUN(rc, "pools", "build", "--pool", "mutation");
	CHECK(rc == 0 && strstr(o, "queued for the daemon"));
	char v[16] = "";
	dm_ctl_get(db, "pools:request", v, sizeof v);
	CHECK(!strcmp(v, "mutation"));
	free(o);
	flock(fd, LOCK_UN);
	close(fd);
	unlink(p);
	dm_ctl_put(db, "pools:request", "");
}

// p4 fields has its own usage; the p4 catch-all answers with the ladder usage
static void test_p4_dispatch(void) {
	int rc;
	char* o = RUN(rc, "p4", "fields");
	CHECK(rc == 1 && strstr(o, "usage: derived p4 fields"));
	free(o);
}

// a copy of the first line that holds key (empty when absent), so two reports can be compared
static char* line_with(const char* o, const char* key) {
	const char* p = strstr(o, key);
	const char* e = p ? strchr(p, '\n') : NULL;
	size_t n = p ? (size_t) ((e ? e : p + strlen(p)) - p) : 0;
	char* s = malloc(n + 1);
	memcpy(s, p ? p : "", n);
	s[n] = 0;
	return s;
}

// the training captures are in no corpus figure; their own section covers the Drupal family only
static void test_headline(void) {
	int rc;
	char* o0 = RUN(rc, "report");
	char *q0 = line_with(o0, "Headline figures (Q3 and above)"),
		 *m0 = line_with(o0, "M3 oracle bytes / raw bytes");
	free(o0);
	const char* cap =
		"{\"pages\":10,\"live_pages\":10,\"dead_pages\":0,\"zero_pages\":0,\"raw_bytes\":40960,"
		"\"cost_oracle\":%d,\"cost_zstd1\":%d,\"verified\":10,\"verify_failures\":0,\"cost_by_"
		"pred\":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0],"
		"\"best_count\":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,10],\"changed_hist\":[10,0,0,0,0,0,0,0,0,0,0,"
		"0,0]}";
	char js[700];
	dm_db_run(
		db,
		"INSERT INTO binaries(id, sha256, domain, family, validation, split, q) VALUES"
		" (80, 'cap80', 'mixed', 80, 1, 0, 5)",
		""
	);
	dm_db_run(
		db,
		"INSERT INTO snapshots(id, binary, ladder, status, validation, path) VALUES"
		" (80, 80, 6, 'priced', 0, "
		"'/d/keep/import/snapshots/p4cap-drupal-admin/0007-r2-login.mem'),"
		" (81, 80, 6, 'priced', 0, '/d/keep/import/snapshots/p4cap-drupal-warm/0001-r2-home.mem'),"
		" (82, 80, 6, 'priced', 0, "
		"'/d/keep/import/snapshots/p4cap-thunder-admin/0002-r2-admin.mem'),"
		" (83, 80, 6, 'priced', 0, "
		"'/d/keep/import/snapshots/p4cap-wordpress-admin/0003-r2-admin.mem')",
		""
	);
	snprintf(js, sizeof js, cap, 4096, 20000);
	dm_db_run(db, "INSERT INTO snap_stats(snapshot, json) VALUES(80, ?)", "s", js);
	snprintf(js, sizeof js, cap, 8192, 10000);
	dm_db_run(db, "INSERT INTO snap_stats(snapshot, json) VALUES(81, ?)", "s", js);
	snprintf(js, sizeof js, cap, 4096, 20000);
	dm_db_run(db, "INSERT INTO snap_stats(snapshot, json) VALUES(82, ?)", "s", js);
	dm_db_run(db, "INSERT INTO snap_stats(snapshot, json) VALUES(83, ?)", "s", js);
	const char* ana =
		"{\"checkpoints\":{\"snapshots\":19281,\"pagehash_expansion\":29.8,\"derived_expansion\":"
		"419.6,"
		"\"chain_median_pagehash_expansion\":12.5,\"chain_median_derived_expansion\":31.2},"
		"\"headline_q4_adapters\":{\"rows\":500,\"families\":3,\"workload_families\":2,\"m3\":["
		"{\"regime\":\"oracle_std\",\"weighting\":\"byte\",\"value\":0.25,\"lo\":0.2,\"hi\":0.3},"
		"{\"regime\":\"zstd1_live\",\"weighting\":\"byte\",\"value\":0.5,\"lo\":0.4,\"hi\":0.6}]}}";
	dm_db_run(db, "INSERT INTO analysis_runs(id, at, json) VALUES(900, 1, ?)", "s", ana);

	char* o = RUN(rc, "report");
	char *q1 = line_with(o, "Headline figures (Q3 and above)"),
		 *m1 = line_with(o, "M3 oracle bytes / raw bytes");
	CHECK(strcmp(q0, q1) == 0 && strcmp(m0, m1) == 0);
	// a capture binary that lost its validation flag still stays out of the corpus lines
	dm_db_run(db, "UPDATE binaries SET validation=0 WHERE id=80", "");
	char* o2 = RUN(rc, "report");
	char *q2 = line_with(o2, "Headline figures (Q3 and above)"),
		 *m2 = line_with(o2, "M3 oracle bytes / raw bytes");
	CHECK(strcmp(q0, q2) == 0 && strcmp(m0, m2) == 0);
	free(o2);
	free(q2);
	free(m2);
	dm_db_run(db, "UPDATE binaries SET validation=1 WHERE id=80", "");
	CHECK(
		strstr(o, "## Headline") && strstr(o, "page-hash 29.8x (chain median 12.5x)") &&
		strstr(o, "derived 419.6x (chain median 31.2x) over 19281 snapshots")
	);
	CHECK(
		strstr(o, "Q4 adapters") && strstr(o, "oracle share of raw 0.2500 (0.2000 to 0.3000)") &&
		strstr(o, "zstd-1 (live) share of raw 0.5000 (0.4000 to 0.6000)")
	);
	CHECK(strstr(o, "population by Q level") && strstr(o, "raw GiB"));
	const char* sec = strstr(o, "## Training captures (ladder 6)");
	CHECK(
		sec &&
		strstr(sec, "snapshots 3, raw 122880 B, oracle ratio 7.5000, zstd-1 per page ratio 2.4576")
	);
	const char* end = sec ? strstr(sec + 1, "\n## ") : NULL;
	CHECK(sec && (!end || !memmem(sec, (size_t) (end - sec), "wordpress", 9)));
	CHECK(
		sec && strstr(sec, "drupal: 2 snapshots, 2 workload families") &&
		strstr(sec, "thunder: 1 snapshots, 1 workload families")
	);
	CHECK(sec && strstr(sec, "binary families 1, deployment families 2, workload families 3"));
	CHECK(
		strstr(o, "production fixtures: binary families") && strstr(o, "workload families") &&
		strstr(o, "counted apart")
	);
	free(o);
	free(q0);
	free(m0);
	free(q1);
	free(m1);

	dm_db_run(db, "DELETE FROM analysis_runs WHERE id=900", "");
	dm_db_run(db, "DELETE FROM snap_stats WHERE snapshot IN (80, 81, 82, 83)", "");
	dm_db_run(db, "DELETE FROM snapshots WHERE id IN (80, 81, 82, 83)", "");
	dm_db_run(db, "DELETE FROM binaries WHERE id=80", "");
}

int main(void) {
	make_root(root, sizeof root);
	char dir[700], dbp[700];
	snprintf(dir, sizeof dir, "%s/logs", root);
	dm_log_init(dir);
	snprintf(dbp, sizeof dbp, "%s/state/engine.db", root);
	dm_error e;
	if (dm_db_open(dbp, &db, &e)) {
		fprintf(stderr, "%s\n", e.msg);
		return 2;
	}
	test_settings();
	test_pools_queue();
	test_pause();
	seed();
	test_status_progress();
	test_errors();
	test_retry_discard_reprocess();
	test_repair_parents();
	test_night_cmd();
	test_corpus_and_import();
	test_report();
	test_headline();
	test_analysis_inputs();
	test_reap_tail_selftest_archive();
	test_p4_dispatch();
	dm_db_close(db);
	return t_done("test_ctl");
}
