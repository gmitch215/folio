#include "../../src/control/ctl.h"
#include "../../src/core/db.h"
#include "../../src/core/log.h"
#include "../../src/pipeline/gen.h"
#include "../../src/pipeline/stage.h"
#include "core_test.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>

static char root[600];

static dm_db* open_db(void) {
	char p[800];
	dm_error e;
	dm_db* db = NULL;
	snprintf(p, sizeof p, "%s/state/engine.db", root);
	if (dm_db_open(p, &db, &e)) {
		fprintf(stderr, "open: %s\n", e.msg);
		exit(2);
	}
	return db;
}

static void write_mem(const char* dir, const char* name, int seed) {
	char p[900];
	uint8_t img[4 * DM_PAGE];
	memset(img, 0, sizeof img);
	for (int i = 0; i < 100; i++) img[DM_PAGE + i] = (uint8_t) (seed * 31 + i);
	snprintf(p, sizeof p, "%s/%s", dir, name);
	FILE* f = fopen(p, "wb");
	fwrite(img, 1, sizeof img, f);
	fclose(f);
}

static int run(const char* a, const char* b, const char* c, const char* d, const char* e) {
	char* argv[8] = {
		(char*) "import-snapshots", (char*) a, (char*) b, (char*) c, (char*) d, (char*) e, NULL
	};
	int argc = 1;
	while (argv[argc]) argc++;
	return dm_import_snapshots_main(argc, argv);
}

static void test_import_snapshots(void) {
	char src[800], wasm[900], tmp[800];
	snprintf(tmp, sizeof tmp, "%s/keep/importsrc", root);
	mkdir(tmp, 0755);
	snprintf(src, sizeof src, "%s/chain", tmp);
	mkdir(src, 0755);
	write_mem(src, "03.mem", 3);
	write_mem(src, "01.mem", 1);
	write_mem(src, "02.mem", 2);
	char junk[900];
	snprintf(junk, sizeof junk, "%s/notes.txt", src);
	put_file(junk, "not a snapshot");
	snprintf(junk, sizeof junk, "%s/.hidden.mem", src);
	put_file(junk, "x");
	snprintf(junk, sizeof junk, "%s/sub", src);
	mkdir(junk, 0755);

	// a real module for the instantiate image
	dm_buf m = {0};
	dm_gen_truth truth;
	dm_error e;
	CHECK(dm_gen_module(5, &m, &truth, &e) == DM_OK);
	snprintf(wasm, sizeof wasm, "%s/mod.wasm", tmp);
	CHECK(dm_write_file(wasm, m.p, m.n, &e) == DM_OK);
	char sha[65];
	dm_sha256_hex(m.p, m.n, sha);
	dm_buf_free(&m);

	CHECK(run(src, "--label", "t1", "--module", wasm) == 0);
	dm_db* db = open_db();
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM snapshots WHERE validation=1 AND run_dyn=0 AND ladder=3",
			""
		) == 3
	);
	// an imported chain is Q5
	CHECK(dm_db_i64(db, -1, "SELECT q FROM binaries WHERE sha256=?", "s", sha) == 5);
	char prefix[900];
	snprintf(prefix, sizeof prefix, "%s/keep/import/snapshots/t1/", root);
	char p1[900], p2[900], p3[900];
	snprintf(p1, sizeof p1, "%s01.mem", prefix);
	snprintf(p2, sizeof p2, "%s02.mem", prefix);
	snprintf(p3, sizeof p3, "%s03.mem", prefix);
	CHECK(exists(p1) && exists(p2) && exists(p3));
	int64_t i1 = dm_db_i64(db, 0, "SELECT id FROM snapshots WHERE path=?", "s", p1);
	int64_t i2 = dm_db_i64(db, 0, "SELECT id FROM snapshots WHERE path=?", "s", p2);
	int64_t i3 = dm_db_i64(db, 0, "SELECT id FROM snapshots WHERE path=?", "s", p3);
	CHECK(i1 > 0 && i2 == i1 + 1 && i3 == i2 + 1);
	CHECK(dm_db_i64(db, -1, "SELECT COALESCE(parent,0) FROM snapshots WHERE id=?", "l", i1) == 0);
	CHECK(dm_db_i64(db, -1, "SELECT parent FROM snapshots WHERE id=?", "l", i2) == i1);
	CHECK(dm_db_i64(db, -1, "SELECT parent FROM snapshots WHERE id=?", "l", i3) == i2);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM jobs WHERE stage='price' AND status='pending'", ""
		) == 3
	);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM binaries WHERE sha256=? AND validation=1 AND stage='static'", "s",
			sha
		) == 1
	);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM jobs WHERE stage='static'", "") == 1);
	char bp[900];
	dm_bin_path(bp, sizeof bp, sha);
	CHECK(exists(bp));
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM sources WHERE id='snapshots-t1' AND grp='validation' AND "
			"status='done'",
			""
		) == 1
	);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM snapshots WHERE binary=(SELECT id FROM binaries WHERE sha256=?)",
			"s", sha
		) == 3
	);

	// a second run adds nothing
	CHECK(run(src, "--label", "t1", "--module", wasm) == 0);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM snapshots", "") == 3);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM jobs WHERE stage='price'", "") == 3);

	// no module: a placeholder binary with size 0 and no static job
	CHECK(run(src, "--label", "t2", NULL, NULL) == 0);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM snapshots", "") == 6);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM binaries WHERE size=0 AND validation=1 AND status='done'",
			""
		) == 1
	);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM jobs WHERE stage='static'", "") == 1);

	// refusals
	CHECK(run(src, "--label", "bad/label", NULL, NULL) == 1);
	CHECK(run(src, "--label", ".hidden", NULL, NULL) == 1);
	CHECK(run(src, NULL, NULL, NULL, NULL) == 1);
	CHECK(run("/nonexistent/dir", "--label", "t3", NULL, NULL) == 1);
	char notwasm[900];
	snprintf(notwasm, sizeof notwasm, "%s/notwasm.wasm", tmp);
	put_file(notwasm, "this is text");
	CHECK(run(src, "--label", "t3", "--module", notwasm) == 1);
	char empty[900];
	snprintf(empty, sizeof empty, "%s/emptydir", tmp);
	mkdir(empty, 0755);
	CHECK(run(empty, "--label", "t4", NULL, NULL) == 1);

	// a destination that resolves outside ROOT is refused after the directory exists
	char evil[900], outside[] = "/tmp/integ-evil-XXXXXX";
	CHECK(mkdtemp(outside) != NULL);
	snprintf(evil, sizeof evil, "%s/keep/import/snapshots/evil", root);
	CHECK(symlink(outside, evil) == 0);
	CHECK(run(src, "--label", "evil", NULL, NULL) == 1);
	char leaked[900];
	snprintf(leaked, sizeof leaked, "%s/01.mem", outside);
	CHECK(!exists(leaked));
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM snapshots", "") == 6);
	dm_db_close(db);
}

static void test_gen_synthetic(void) {
	char* argv[] = {(char*) "gen-synthetic", (char*) "3", (char*) "--seed", (char*) "7", NULL};
	CHECK(dm_gen_synthetic_main(4, argv) == 0);
	char p[900];
	for (int s = 7; s < 10; s++) {
		snprintf(p, sizeof p, "%s/keep/import/synthetic/gen-%d.wasm", root, s);
		CHECK(exists(p));
		snprintf(p, sizeof p, "%s/keep/synthetic/truth/gen-%d.tsv", root, s);
		CHECK(exists(p));
	}
	snprintf(p, sizeof p, "%s/keep/import/synthetic/gen-10.wasm", root);
	CHECK(!exists(p));
	dm_db* db = open_db();
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM sources WHERE id='synthetic-synthetic' AND domain='synthetic'"
			" AND kind='local' AND grp='' AND expect=3",
			""
		) == 1
	);
	dm_db_close(db);
	// the same bytes for the same seed
	dm_buf a = {0}, b = {0};
	snprintf(p, sizeof p, "%s/keep/import/synthetic/gen-8.wasm", root);
	CHECK(dm_read_file(p, &a, 0, NULL) == DM_OK);
	dm_gen_truth truth;
	CHECK(dm_gen_module(8, &b, &truth, NULL) == DM_OK && a.n == b.n && memcmp(a.p, b.p, a.n) == 0);
	dm_buf_free(&a);
	dm_buf_free(&b);
	char* bad1[] = {(char*) "gen-synthetic", (char*) "0", NULL};
	char* bad2[] = {(char*) "gen-synthetic", (char*) "2", (char*) "--label", (char*) "a/b", NULL};
	char* bad3[] = {(char*) "gen-synthetic", NULL};
	CHECK(dm_gen_synthetic_main(2, bad1) == 1);
	CHECK(dm_gen_synthetic_main(4, bad2) == 1);
	CHECK(dm_gen_synthetic_main(1, bad3) == 1);
}

static void test_source_max_bytes(void) {
	dm_db* db = open_db();
	dm_source s;
	memset(&s, 0, sizeof s);
	snprintf(s.id, sizeof s.id, "big");
	snprintf(s.kind, sizeof s.kind, "archive");
	snprintf(s.domain, sizeof s.domain, "mixed");
	s.tier = 1;
	dm_kv kv[2] = {{"url", "https://example.invalid/a.zip"}, {"max_bytes", "1610612736"}};
	s.kv = kv;
	s.nkv = 2;
	dm_source plain = s;
	snprintf(plain.id, sizeof plain.id, "plain");
	plain.nkv = 1;
	int a = 0, c = 0, same = 0;
	dm_ctl_add_source(db, &s, 536870912, "", 1, "", &a, &c, &same);
	dm_ctl_add_source(db, &plain, 536870912, "", 1, "", &a, &c, &same);
	CHECK(dm_db_i64(db, 0, "SELECT max_bytes FROM sources WHERE id='big'", "") == 1610612736);
	CHECK(dm_db_i64(db, 0, "SELECT max_bytes FROM sources WHERE id='plain'", "") == 536870912);
	CHECK(dm_db_i64(db, 0, "SELECT spec LIKE '%1610612736%' FROM sources WHERE id='big'", "") == 1);
	dm_db_close(db);
}

#define CHECKF(c, ...)                                                                             \
	do {                                                                                           \
		t_n++;                                                                                     \
		if (!(c)) {                                                                                \
			t_f++;                                                                                 \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                   \
			fprintf(stderr, __VA_ARGS__);                                                          \
			fputc('\n', stderr);                                                                   \
		}                                                                                          \
	} while (0)

static void manifest_case(const char* dir, const char* json, int want, const char* what) {
	char p[800];
	snprintf(p, sizeof p, "%s/manifest.json", dir);
	dm_error e = {0};
	CHECKF(dm_write_file(p, json, strlen(json), &e) == DM_OK, "write %s", what);
	dm_alloc_hint h;
	int rc = dm_manifest_load(dir, &h, &e);
	CHECKF((want > 0) ? rc == 1 : rc < 0, "manifest %s: rc %d", what, rc);
}

// manifest.json: whole numbers below 2^32, a power-of-two alignment, a JSON object; anything else
// is refused
static void test_manifest(void) {
	char dir[800];
	snprintf(dir, sizeof dir, "%s/manifest-parse", root);
	mkdir(dir, 0755);
	dm_alloc_hint h;
	dm_error e = {0};
	char p[800];
	snprintf(p, sizeof p, "%s/manifest.json", dir);
	unlink(p);
	CHECKF(dm_manifest_load(dir, &h, &e) == 0, "absent manifest is not 0");
	CHECKF(!h.has_heap_base && !h.has_brk, "absent manifest set fields");

	manifest_case(
		dir,
		"{\"heap_base\": 65536, \"brk\": 131072, \"stack_lo\": 4096, \"stack_hi\": 65536,"
		" \"mstate\": 65600, \"malloc_alignment\": 8, \"unknown\": \"kept\"}",
		1, "full"
	);
	CHECKF(dm_manifest_load(dir, &h, &e) == 1, "full manifest rc");
	CHECKF(h.has_heap_base && h.heap_base == 65536, "heap_base");
	CHECKF(h.has_brk && h.brk == 131072, "brk");
	CHECKF(h.has_stack && h.stack_lo == 4096 && h.stack_hi == 65536, "stack");
	CHECKF(h.has_mstate && h.mstate == 65600, "mstate");
	CHECKF(h.has_align && h.malloc_alignment == 8, "malloc_alignment");

	manifest_case(dir, "{\"heap_base\": 12805488}", 1, "heap_base only");
	CHECKF(
		dm_manifest_load(dir, &h, &e) == 1 && h.has_heap_base && !h.has_brk && !h.has_align,
		"heap_base only fields"
	);
	manifest_case(dir, "{\"heap_base\": ", -1, "truncated");
	manifest_case(dir, "[1, 2]", -1, "not an object");
	manifest_case(dir, "{\"heap_base\": \"0x10000\"}", -1, "string number");
	manifest_case(dir, "{\"heap_base\": -1}", -1, "negative");
	manifest_case(dir, "{\"heap_base\": 4294967296}", -1, "above 2^32");
	manifest_case(dir, "{\"malloc_alignment\": 12}", -1, "alignment not a power of two");
	manifest_case(dir, "{\"malloc_alignment\": 0}", -1, "alignment zero");
	unlink(p);
}

// the copy of a snapshot's manifest sits beside its snapshots in keep/import/snapshots/<label>
static void test_import_manifest_copy(void) {
	char src[800], dest[800], mf[800], got[800];
	snprintf(src, sizeof src, "%s/keep/importsrc/manifested", root);
	mkdir(src, 0755);
	write_mem(src, "00-boot.mem", 7);
	snprintf(mf, sizeof mf, "%s/manifest.json", src);
	const char* json = "{\"heap_base\": 65536}";
	dm_error e = {0};
	CHECKF(dm_write_file(mf, json, strlen(json), &e) == DM_OK, "write manifest");
	CHECKF(run(src, "--label", "manifested", NULL, NULL) == 0, "import with a manifest");
	snprintf(dest, sizeof dest, "%s/keep/import/snapshots/manifested/manifest.json", root);
	dm_buf b = {0};
	CHECKF(
		dm_read_file(dest, &b, 4096, &e) == DM_OK && b.n == strlen(json) &&
			memcmp(b.p, json, b.n) == 0,
		"manifest not copied beside the snapshots"
	);
	dm_buf_free(&b);
	snprintf(got, sizeof got, "%s/keep/import/snapshots/manifested/00-boot.mem", root);
	CHECKF(access(got, F_OK) == 0, "snapshot not copied");
}

// a per-snapshot manifest and its ledger are copied beside the snapshot; a peak copy is not a
// snapshot
static void test_import_ledger_copy(void) {
	char src[800], dest[800], p[900];
	snprintf(src, sizeof src, "%s/keep/importsrc/ledgered", root);
	mkdir(src, 0755);
	write_mem(src, "00-boot.mem", 8);
	write_mem(src, "00-boot.peak.mem", 8);
	dm_error e = {0};
	snprintf(p, sizeof p, "%s/00-boot.manifest.json", src);
	CHECKF(dm_write_file(p, "{\"heap_base\": 65536}", 20, &e) == DM_OK, "write snapshot manifest");
	snprintf(p, sizeof p, "%s/00-boot.ledger.bin", src);
	CHECKF(dm_write_file(p, "ledger", 6, &e) == DM_OK, "write ledger");
	CHECKF(run(src, "--label", "ledgered", NULL, NULL) == 0, "import with a ledger");
	snprintf(dest, sizeof dest, "%s/keep/import/snapshots/ledgered/00-boot.ledger.bin", root);
	dm_buf b = {0};
	CHECKF(
		dm_read_file(dest, &b, 4096, &e) == DM_OK && b.n == 6 && memcmp(b.p, "ledger", 6) == 0,
		"ledger not copied beside the snapshot"
	);
	dm_buf_free(&b);
	snprintf(dest, sizeof dest, "%s/keep/import/snapshots/ledgered/00-boot.manifest.json", root);
	CHECKF(exists(dest), "per-snapshot manifest not copied");
	snprintf(dest, sizeof dest, "%s/keep/import/snapshots/ledgered/00-boot.peak.mem", root);
	CHECKF(!exists(dest), "peak copy imported as a snapshot");
}

static int retag(const char* pat, const char* group) {
	char* argv[6] = {(char*) "retag-snapshots", (char*) pat, (char*) "--group", (char*) group,
					 (char*) "--here",          NULL};
	return dm_retag_snapshots_main(5, argv);
}

// --group train imports a capture chain; retag moves chains between the groups, re-prices them,
// drops their pending m13 jobs and moves the old rows aside
static void test_group_and_retag(void) {
	char src[800], p[900], q[900];
	snprintf(src, sizeof src, "%s/keep/importsrc/grp", root);
	mkdir(src, 0755);
	write_mem(src, "00-a.mem", 4);
	write_mem(src, "01-b.mem", 5);
	char* argv[] = {(char*) "import-snapshots", src,
					(char*) "--label",          (char*) "cap-t",
					(char*) "--group",          (char*) "train",
					(char*) "--here",           NULL};
	CHECK(dm_import_snapshots_main(7, argv) == 0);
	argv[5] = (char*) "bogus";
	CHECK(dm_import_snapshots_main(7, argv) == 1);
	dm_db* db = open_db();
	snprintf(p, sizeof p, "%s/keep/import/snapshots/cap-t/", root);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM snapshots WHERE substr(path,1,length(?1))=?1 AND ladder=6"
			" AND validation=0",
			"s", p
		) == 2
	);

	// two validation chains under one prefix and one outside it
	CHECK(run(src, "--label", "rt-a", "--here", NULL) == 0);
	CHECK(run(src, "--label", "rt-b", "--here", NULL) == 0);
	CHECK(run(src, "--label", "other", "--here", NULL) == 0);
	snprintf(p, sizeof p, "%s/keep/import/snapshots/rt-a/00-a.mem", root);
	int64_t a0 = dm_db_i64(db, 0, "SELECT id FROM snapshots WHERE path=?", "s", p);
	CHECK(a0 > 0);
	dm_db_run(db, "UPDATE jobs SET status='done' WHERE stage='price'", "");
	dm_job_enqueue(db, "m13", a0);
	snprintf(p, sizeof p, "%s/keep/rows-validation", root);
	dm_mkdir_p(p, NULL);
	snprintf(p, sizeof p, "%s/keep/rows-validation/%lld.bin", root, (long long) a0);
	put_file(p, "rows");

	CHECK(retag("rt-*", "nonsense") == 1);
	CHECK(retag("bad/label", "train") == 1);
	CHECK(retag("rt-*", "train") == 0);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM snapshots WHERE path LIKE '%/rt-%' AND ladder=6 AND"
			" validation=0",
			""
		) == 4
	);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM snapshots WHERE path LIKE '%/other/%' AND ladder=3 AND"
			" validation=1",
			""
		) == 2
	);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM jobs j JOIN snapshots sn ON sn.id=j.ref WHERE"
			" j.stage='price' AND j.status='pending' AND sn.path LIKE '%/rt-%'",
			""
		) == 4
	);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM jobs WHERE stage='price' AND status='pending'", ""
		) == 4
	);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM jobs WHERE stage='m13' AND ref=?", "l", a0) == 0);
	snprintf(q, sizeof q, "%s/keep/retagged/rows-validation/%lld.bin", root, (long long) a0);
	CHECK(!exists(p) && exists(q));
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM events WHERE msg LIKE 'retag rt-*: 4 snapshots%'", ""
		) == 1
	);

	// an exact label, back to the validation group; a second run finds nothing to move
	CHECK(retag("rt-b", "validation") == 0);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM snapshots WHERE path LIKE '%/rt-b/%' AND ladder=3 AND"
			" validation=1",
			""
		) == 2
	);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM snapshots WHERE path LIKE '%/rt-a/%' AND ladder=6", ""
		) == 2
	);
	CHECK(retag("rt-b", "validation") == 0);

	// a listed snapshot goes back to validation and its pool samples are dropped
	snprintf(p, sizeof p, "%s/keep/import/snapshots/rt-a/01-b.mem", root);
	int64_t a1 = dm_db_i64(db, 0, "SELECT id FROM snapshots WHERE path=?", "s", p);
	dm_cfg cfg;
	dm_cfg_defaults(&cfg);
	static dm_sample smp;
	memset(&smp, 0, sizeof smp);
	smp.family = 3;
	for (uint32_t i = 0; i < 4; i++) {
		smp.snap_id = (uint32_t) (i % 2 ? a1 : a0);
		smp.page = i;
		CHECK(dm_sample_offer(db, &cfg, &smp) == 1);
	}
	snprintf(q, sizeof q, "%s/keep/held.list", root);
	char body[1000];
	snprintf(body, sizeof body, "%s\n\n/nowhere/x.mem\n", p);
	put_file(q, body);
	char* largv[] = {(char*) "retag-snapshots", (char*) "--list", q,   (char*) "--group",
					 (char*) "validation",      (char*) "--here", NULL};
	CHECK(dm_retag_snapshots_main(6, largv) == 0);
	CHECK(dm_db_i64(db, 0, "SELECT ladder*10+validation FROM snapshots WHERE id=?", "l", a1) == 31);
	CHECK(dm_db_i64(db, 0, "SELECT ladder FROM snapshots WHERE id=?", "l", a0) == 6);
	CHECK(dm_db_i64(db, 0, "SELECT n FROM quota WHERE bucket='samp:total'", "") == 2);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM events WHERE msg LIKE '%2 pool samples dropped%'", ""
		) == 1
	);
	largv[2] = (char*) "/nonexistent/list";
	CHECK(dm_retag_snapshots_main(6, largv) == 1);

	// queued requests run in the daemon's pass and are cleared
	CHECK(dm_ctl_put(db, "retag:req:rt-a", "validation") == DM_OK);
	CHECK(dm_ctl_put(db, "retag:req:other", "junk") == DM_OK);
	CHECK(dm_retag_pending(db) == 2);
	CHECK(dm_db_i64(db, -1, "SELECT count(*) FROM control WHERE k LIKE 'retag:req:%'", "") == 0);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM snapshots WHERE path LIKE '%/rt-a/%' AND ladder=3", ""
		) == 2
	);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM snapshots WHERE path LIKE '%/other/%' AND ladder=3", ""
		) == 2
	);
	// a queued list request carries its file after the group
	snprintf(body, sizeof body, "train\t%s", q);
	CHECK(dm_ctl_put(db, "retag:req:list-held", body) == DM_OK);
	CHECK(dm_retag_pending(db) == 1);
	CHECK(dm_db_i64(db, 0, "SELECT ladder FROM snapshots WHERE id=?", "l", a1) == 6);
	dm_db_close(db);
}

// with a daemon alive the import is recorded as a control request and runs nothing in-process
static void test_import_queue(void) {
	char src[800], p[800], dest[900];
	snprintf(src, sizeof src, "%s/keep/importsrc/queued", root);
	mkdir(src, 0755);
	write_mem(src, "00-q.mem", 9);
	snprintf(p, sizeof p, "%s/state/daemon.pid", root);
	int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
	CHECKF(fd >= 0 && write(fd, "1", 1) == 1 && flock(fd, LOCK_EX) == 0, "fake daemon lock");
	dm_db* db = open_db();
	int64_t before = dm_db_i64(db, 0, "SELECT count(*) FROM snapshots", "");
	CHECKF(run(src, "--label", "queued1", NULL, NULL) == 0, "queue rc");
	CHECKF(run(src, "--label", "queued2", NULL, NULL) == 0, "second queue rc");
	CHECKF(
		dm_db_i64(db, -1, "SELECT count(*) FROM snapshots", "") == before,
		"queued import ran in-process"
	);
	CHECKF(
		dm_db_i64(db, 0, "SELECT count(*) FROM control WHERE k LIKE 'import:req:%'", "") == 2,
		"two requests are not both held"
	);
	char v[700] = "";
	CHECKF(
		dm_ctl_get(db, "import:req:queued1", v, sizeof v) == 0 && strstr(v, src), "request value"
	);
	snprintf(dest, sizeof dest, "%s/keep/import/snapshots/queued1", root);
	CHECKF(!exists(dest), "login user wrote into keep/");
	dm_ctl_del(db, "import:req:queued1");
	dm_ctl_del(db, "import:req:queued2");
	flock(fd, LOCK_UN);
	close(fd);
	unlink(p);
	dm_db_close(db);
}

// the daemon's pass runs each queued request once, clears it, and leaves the chain as the
// in-process import would
static void test_import_pending(void) {
	char src[800], dest[900], p[900];
	snprintf(src, sizeof src, "%s/keep/importsrc/drained", root);
	mkdir(src, 0755);
	write_mem(src, "00-d.mem", 6);
	write_mem(src, "01-d.mem", 6);
	dm_db* db = open_db();
	char val[900];
	snprintf(val, sizeof val, "%s\t", src);
	CHECKF(dm_ctl_put(db, "import:req:drained", val) == DM_OK, "queue write");
	CHECKF(dm_import_pending(db) == 1, "pending pass did not run the request");
	CHECKF(
		dm_db_i64(db, -1, "SELECT count(*) FROM control WHERE k LIKE 'import:req:%'", "") == 0,
		"request not cleared"
	);
	snprintf(dest, sizeof dest, "%s/keep/import/snapshots/drained/01-d.mem", root);
	CHECKF(exists(dest), "queued snapshot not imported");
	snprintf(p, sizeof p, "%s/keep/import/snapshots/drained/00-d.mem", root);
	CHECKF(
		dm_db_i64(db, 0, "SELECT count(*) FROM snapshots WHERE path=?", "s", p) == 1,
		"chain row missing"
	);
	CHECKF(dm_import_pending(db) == 0, "an empty queue ran something");
	dm_db_close(db);
}

// the layout facts Drupflare writes under "layout" are read when the top level lacks them
static void test_manifest_layout_fallback(void) {
	char dir[800];
	snprintf(dir, sizeof dir, "%s/manifest-layout", root);
	mkdir(dir, 0755);
	dm_alloc_hint h;
	dm_error e = {0};
	manifest_case(
		dir,
		"{\"layout\": {\"heap_base\": 65536, \"brk\": 131072, \"stack_lo\": 4096,"
		" \"stack_hi\": 65536, \"mstate\": 65600, \"malloc_alignment\": 8, \"off_top\": 24}}",
		1, "layout only"
	);
	CHECKF(dm_manifest_load(dir, &h, &e) == 1, "layout manifest rc");
	CHECKF(h.has_heap_base && h.heap_base == 65536, "layout heap_base");
	CHECKF(h.has_brk && h.brk == 131072, "layout brk");
	CHECKF(h.has_stack && h.stack_lo == 4096 && h.stack_hi == 65536, "layout stack");
	CHECKF(h.has_mstate && h.mstate == 65600, "layout mstate");
	CHECKF(h.has_align && h.malloc_alignment == 8, "layout malloc_alignment");
	manifest_case(
		dir, "{\"heap_base\": 4096, \"layout\": {\"heap_base\": 65536}}", 1, "top level wins"
	);
	CHECKF(
		dm_manifest_load(dir, &h, &e) == 1 && h.heap_base == 4096, "top-level heap_base precedence"
	);
	char p[800];
	snprintf(p, sizeof p, "%s/manifest.json", dir);
	unlink(p);
}

// <stem>.manifest.json beside a .mem decides the recognizer's mode before the directory's
// manifest.json
static void test_snapshot_manifest_precedence(void) {
	char dir[800], snap[900], p[900];
	snprintf(dir, sizeof dir, "%s/keep/importsrc/precedence", root);
	mkdir(dir, 0755);
	write_mem(dir, "00-a.mem", 4);
	snprintf(snap, sizeof snap, "%s/00-a.mem", dir);
	snprintf(p, sizeof p, "%s/00-a.manifest.json", dir);
	dm_error e = {0};
	unlink(p);
	snprintf(p, sizeof p, "%s/manifest.json", dir);
	unlink(p);

	dm_mem m;
	dm_alloc_map map;
	CHECKF(dm_snapshot_load(snap, &m, &e) == DM_OK, "load snapshot");

	// a directory manifest alone applies
	CHECKF(dm_write_file(p, "{\"heap_base\": 3}", 16, &e) == DM_OK, "write dir manifest");
	memset(&map, 0, sizeof map);
	CHECKF(
		dm_alloc_recognize_snapshot(snap, &m, NULL, &map, &e) == DM_OK &&
			!strcmp(map.mode, "refused"),
		"directory manifest not read (mode %s)", map.mode
	);
	dm_alloc_map_free(&map);

	// the per-snapshot file wins: an empty one makes the walk inferred, not refused
	snprintf(p, sizeof p, "%s/00-a.manifest.json", dir);
	CHECKF(dm_write_file(p, "{}", 2, &e) == DM_OK, "write snapshot manifest");
	memset(&map, 0, sizeof map);
	CHECKF(
		dm_alloc_recognize_snapshot(snap, &m, NULL, &map, &e) == DM_OK &&
			strcmp(map.mode, "refused"),
		"per-snapshot manifest not preferred (mode %s)", map.mode
	);
	dm_alloc_map_free(&map);

	// and a per-snapshot file that refuses is the one that is reported
	CHECKF(
		dm_write_file(p, "{\"heap_base\": 3}", 16, &e) == DM_OK, "write refusing snapshot manifest"
	);
	memset(&map, 0, sizeof map);
	CHECKF(
		dm_alloc_recognize_snapshot(snap, &m, NULL, &map, &e) == DM_OK &&
			!strcmp(map.mode, "refused"),
		"refusing per-snapshot manifest not used (mode %s)", map.mode
	);
	dm_alloc_map_free(&map);
	dm_mem_free(&m);
	unlink(p);
	snprintf(p, sizeof p, "%s/manifest.json", dir);
	unlink(p);
}

int main(void) {
	make_root(root, sizeof root);
	char logs[700];
	snprintf(logs, sizeof logs, "%s/logs", root);
	dm_log_init(logs);
	test_manifest();
	test_manifest_layout_fallback();
	test_import_snapshots();
	test_import_manifest_copy();
	test_import_ledger_copy();
	test_group_and_retag();
	test_import_queue();
	test_import_pending();
	test_snapshot_manifest_precedence();
	test_gen_synthetic();
	test_source_max_bytes();
	return t_done("test_import");
}
