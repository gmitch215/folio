#include "../../src/control/ctl.h"
#include "../../src/core/db.h"
#include "../../src/core/log.h"
#include "../../src/core/safeio.h"
#include "../../src/core/shard.h"
#include "../../src/pipeline/gen.h"
#include "../../src/pipeline/stage.h"
#include "core_test.h"

#include <fcntl.h>

static char root[600], spool[700];

static dm_db* open_fresh(const char* name) {
	char p[800];
	dm_error e;
	dm_db* db = NULL;
	snprintf(p, sizeof p, "%s/state/%s.db", root, name);
	if (dm_db_open(p, &db, &e)) {
		fprintf(stderr, "open: %s\n", e.msg);
		exit(2);
	}
	return db;
}

static dm_sample* mk(uint64_t bin, uint32_t snap, uint32_t page, uint32_t fam) {
	static dm_sample s;
	memset(&s, 0, sizeof s);
	s.bin_id = bin;
	s.snap_id = snap;
	s.page = page;
	s.family = fam;
	s.cur[0] = (uint8_t) page;
	s.cur[1] = (uint8_t) (page >> 8);
	s.left[0] = (uint8_t) fam;
	return &s;
}

static int64_t fam_n(dm_db* db, int fam) {
	return dm_db_i64(db, 0, "SELECT count(*) FROM sample_pool WHERE family=?", "i", fam);
}

// #region sample gate

static void test_sample_gate(void) {
	CHECK(dm_sample_allowed(0, 0, 0) == 1);
	CHECK(dm_sample_allowed(1, 0, 0) == 1);
	CHECK(dm_sample_allowed(2, 0, 0) == 0);
	CHECK(dm_sample_allowed(0, 1, 0) == 0);
	CHECK(dm_sample_allowed(1, 0, 1) == 0);
	CHECK(dm_sample_allowed(2, 1, 1) == 0);
}

// #endregion

// #region reservoir

typedef struct {
	int64_t sum, n;
} acc;

static void test_reservoir(void) {
	dm_cfg cfg;
	dm_cfg_defaults(&cfg);
	cfg.sample_cap = 1000; // 2% = 20 per family
	dm_db* db = open_fresh("res1");
	dm_db* db2 = open_fresh("res2");

	// family 1 floods the pool first, family 2 arrives late with a few samples
	for (uint32_t i = 0; i < 10000; i++) dm_sample_offer(db, &cfg, mk(1, 1, i, 1));
	for (uint32_t i = 0; i < 5; i++) CHECK(dm_sample_offer(db, &cfg, mk(2, 1, i, 2)) == 1);
	CHECK(fam_n(db, 1) == 20);
	CHECK(fam_n(db, 2) == 5);
	CHECK(dm_db_i64(db, 0, "SELECT n FROM quota WHERE bucket='samp:total'", "") == 25);

	// uniform within the family: kept pages spread over the whole range, not the first 20 offered
	acc a = {0, 0};
	int low = 0, high = 0;
	char path[800];
	snprintf(path, sizeof path, "%s/keep/samples/pool.bin", root);
	int fd = open(path, O_RDONLY);
	CHECK(fd >= 0);
	for (int slot = 0; slot < 25; slot++) {
		static dm_sample s;
		CHECK(pread(fd, &s, sizeof s, (off_t) slot * (off_t) sizeof s) == (ssize_t) sizeof s);
		if (s.left[0] != 1) continue;
		unsigned page = s.page;
		CHECK(s.cur[0] == (uint8_t) page && s.cur[1] == (uint8_t) (page >> 8));
		a.sum += page;
		a.n++;
		if (page < 5000)
			low++;
		else
			high++;
	}
	close(fd);
	CHECK(a.n == 20);
	CHECK(low >= 4 && high >= 4);
	double mean = (double) a.sum / (double) a.n;
	CHECK(mean > 2500 && mean < 7500);

	// the kept set does not depend on the order of the offers
	for (int i = 9999; i >= 0; i--) dm_sample_offer(db2, &cfg, mk(1, 1, (uint32_t) i, 1));
	char s1[1200] = "", s2[1200] = "";
	CHECK(
		dm_db_str(
			db, s1, sizeof s1,
			"SELECT group_concat(prio) FROM (SELECT prio FROM sample_pool WHERE"
			" family=1 ORDER BY prio)",
			""
		) == 0
	);
	CHECK(
		dm_db_str(
			db2, s2, sizeof s2,
			"SELECT group_concat(prio) FROM (SELECT prio FROM sample_pool WHERE"
			" family=1 ORDER BY prio)",
			""
		) == 0
	);
	CHECK(s1[0] && strcmp(s1, s2) == 0);

	// a retried price job offers the same samples again: nothing is added twice
	CHECK(dm_sample_offer(db, &cfg, mk(2, 1, 0, 2)) == 0);
	CHECK(fam_n(db, 2) == 5);
	dm_db_close(db);
	dm_db_close(db2);
}

// dropping snapshots compacts the pool: no record of theirs stays below the total or in the file,
// moved records keep their family and prio, the counters match, and offers append after it
static void test_sample_drop(void) {
	dm_cfg cfg;
	dm_cfg_defaults(&cfg);
	cfg.sample_cap = 1000;
	dm_db* db = open_fresh("res4");
	for (uint32_t i = 0; i < 30; i++)
		CHECK(dm_sample_offer(db, &cfg, mk(5, 7 + i % 3, i, 1 + i % 4)) == 1);
	int64_t gone[2] = {8, 99};
	int64_t dropped = -1;
	CHECK(dm_sample_drop(db, gone, 2, &dropped) == DM_OK && dropped == 10);
	CHECK(dm_db_i64(db, 0, "SELECT n FROM quota WHERE bucket='samp:total'", "") == 20);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM sample_pool", "") == 20);
	CHECK(dm_db_i64(db, -1, "SELECT max(slot) FROM sample_pool", "") == 19);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM quota q WHERE q.bucket LIKE 'samp:%' AND q.bucket<>'samp:total'"
			" AND q.n<>(SELECT count(*) FROM sample_pool WHERE family=CAST(substr(q.bucket,6) AS "
			"INTEGER))",
			""
		) == 0
	);
	char path[800];
	snprintf(path, sizeof path, "%s/keep/samples/pool.bin", root);
	struct stat st;
	CHECK(stat(path, &st) == 0 && st.st_size == (off_t) (20 * sizeof(dm_sample)));
	int fd = open(path, O_RDONLY);
	int short_read = 0, wrong_snap = 0, wrong_fam = 0;
	for (int slot = 0; slot < 20; slot++) {
		static dm_sample s;
		if (pread(fd, &s, sizeof s, (off_t) slot * (off_t) sizeof s) != (ssize_t) sizeof s)
			short_read++;
		if (s.snap_id == 8 || s.page % 3 != s.snap_id - 7) wrong_snap++;
		if ((int64_t) s.family !=
			dm_db_i64(db, 0, "SELECT family FROM sample_pool WHERE slot=?", "i", slot))
			wrong_fam++;
	}
	close(fd);
	if (short_read || wrong_snap || wrong_fam)
		fprintf(
			stderr, "pool after drop: %d short, %d snap, %d family\n", short_read, wrong_snap,
			wrong_fam
		);
	CHECK(short_read == 0 && wrong_snap == 0 && wrong_fam == 0);
	// nothing listed: no change; the next offer takes slot 20
	CHECK(dm_sample_drop(db, gone, 2, &dropped) == DM_OK && dropped == 0);
	CHECK(dm_sample_offer(db, &cfg, mk(5, 7, 1000, 1)) == 1);
	CHECK(dm_db_i64(db, 0, "SELECT family FROM sample_pool WHERE slot=20", "") == 1);
	dm_db_close(db);
}

static void test_reservoir_pool_cap(void) {
	dm_cfg cfg;
	dm_cfg_defaults(&cfg);
	cfg.sample_cap = 1000;
	dm_db* db = open_fresh("res3");
	// 80 families of 30 offers each: the pool fills at 50 families of 20
	for (int f = 1; f <= 80; f++)
		for (uint32_t i = 0; i < 30; i++)
			dm_sample_offer(db, &cfg, mk((uint64_t) f, 1, i, (uint32_t) f));
	int64_t total = dm_db_i64(db, 0, "SELECT count(*) FROM sample_pool", "");
	CHECK(total == 1000);
	CHECK(dm_db_i64(db, 0, "SELECT n FROM quota WHERE bucket='samp:total'", "") == 1000);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT max(c) FROM (SELECT count(*) c FROM sample_pool GROUP BY family)", ""
		) <= 20
	);
	// late families still get room by taking it from the largest ones
	CHECK(fam_n(db, 80) >= 10);
	CHECK(fam_n(db, 51) >= 10);
	CHECK(dm_db_i64(db, 0, "SELECT count(DISTINCT family) FROM sample_pool", "") > 50);
	// the counters match the table
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM quota q WHERE q.bucket LIKE 'samp:%' AND q.bucket<>'samp:total'"
			" AND q.n<>(SELECT count(*) FROM sample_pool WHERE family=CAST(substr(q.bucket,6) AS "
			"INTEGER))",
			""
		) == 0
	);
	char path[800];
	snprintf(path, sizeof path, "%s/keep/samples/pool.bin", root);
	struct stat st;
	CHECK(stat(path, &st) == 0 && st.st_size == (off_t) (1000 * sizeof(dm_sample)));
	dm_cfg off = cfg;
	off.sample_cap = 0;
	CHECK(dm_sample_offer(db, &off, mk(999, 1, 1, 999)) == 0);
	dm_db_close(db);
}

// #endregion

// #region artifact reaping

static void reg_item_file(dm_db* db, int64_t item, const char* name, char* path, size_t n) {
	dm_error e;
	snprintf(path, n, "%s/fetch/%s", spool, name);
	put_file(path, "fetched artifact bytes");
	CHECK(dm_spool_register(db, path, "item", item, &e) == DM_OK);
}

static int uploaded(dm_db* db, const char* path) {
	return (int) dm_db_i64(db, -1, "SELECT uploaded FROM spool_files WHERE path=?", "s", path);
}

static void test_artifact_reap(void) {
	dm_db* db = open_fresh("reap1");
	dm_error e;
	dm_set_put(db, "reap_mode", "on", &e);
	char none[800], one[800], pend[800], noextract[800];
	reg_item_file(db, 1, "1.bin", none, sizeof none);
	reg_item_file(db, 2, "2.bin", one, sizeof one);
	reg_item_file(db, 3, "3.bin", pend, sizeof pend);
	reg_item_file(db, 4, "4.bin", noextract, sizeof noextract);
	dm_db_run(
		db,
		"INSERT INTO jobs(stage, ref, status) VALUES('extract',1,'done'), ('extract',2,'done'),"
		" ('extract',3,'done'), ('extract',4,'pending')",
		""
	);
	// item 2 produced one binary that is not packed yet; item 3 produced one in a verified pack
	dm_db_run(db, "INSERT INTO binaries(id, sha256, size) VALUES(10,'aa',1), (11,'bb',1)", "");
	dm_db_run(db, "INSERT INTO binary_sources(binary, item) VALUES(10, 2), (11, 3)", "");
	dm_db_run(
		db,
		"INSERT INTO shards(id, kind, status, r2_key, md5) VALUES(5,'bin','uploaded',"
		"'derived/v1/bin/pack-000001.zst','0123456789abcdef0123456789abcdef')",
		""
	);
	dm_db_run(db, "UPDATE binaries SET pack=5 WHERE id=11", "");

	dm_cover_pass(db);
	CHECK(uploaded(db, none) == 1);
	char k[200] = "";
	dm_db_str(db, k, sizeof k, "SELECT r2_key FROM spool_files WHERE path=?", "s", none);
	CHECK(!strcmp(k, "none:no-binaries"));
	CHECK(uploaded(db, one) == 0);
	CHECK(uploaded(db, pend) == 1);
	dm_db_str(db, k, sizeof k, "SELECT r2_key FROM spool_files WHERE path=?", "s", pend);
	CHECK(!strcmp(k, "derived/v1/bin/pack-000001.zst"));
	CHECK(uploaded(db, noextract) == 0);

	// the registry rule of safe_unlink accepts a covered artifact and still refuses the rest
	CHECK(dm_safe_unlink(db, none, &e) == 0 && !exists(none));
	CHECK(dm_safe_unlink(db, pend, &e) == 0 && !exists(pend));
	CHECK(
		dm_safe_unlink(db, one, &e) == DM_EREFUSE && strstr(e.msg, "upload not verified") &&
		exists(one)
	);
	CHECK(dm_safe_unlink(db, noextract, &e) == DM_EREFUSE && exists(noextract));

	// once the binary of item 2 sits in a verified pack the artifact is covered too
	dm_db_run(db, "UPDATE binaries SET pack=5 WHERE id=10", "");
	dm_cover_pass(db);
	CHECK(uploaded(db, one) == 1 && dm_safe_unlink(db, one, &e) == 0 && !exists(one));
	// a failed extraction keeps the artifact for a retry
	dm_db_run(db, "UPDATE jobs SET status='done' WHERE stage='extract' AND ref=4", "");
	dm_cover_pass(db);
	CHECK(uploaded(db, noextract) == 1);
	dm_db_run(db, "UPDATE spool_files SET uploaded=0 WHERE path=?", "s", noextract);
	dm_db_run(db, "UPDATE jobs SET status='failed' WHERE stage='extract' AND ref=4", "");
	// the partial tree it left is covered; the artifact itself stays
	char tree[800];
	snprintf(tree, sizeof tree, "%s/tmp/x4-test", spool);
	dm_mkdir_p(tree, &e);
	strcat(tree, "/member.py");
	put_file(tree, "extracted member");
	CHECK(dm_spool_register(db, tree, "item", 4, &e) == DM_OK);
	dm_db_run(
		db, "INSERT INTO items(id, source, url, artifact_path) VALUES(4, 's', 'u4', ?)", "s",
		noextract
	);
	dm_cover_pass(db);
	CHECK(uploaded(db, noextract) == 0);
	CHECK(uploaded(db, tree) == 1 && dm_safe_unlink(db, tree, &e) == 0 && !exists(tree));
	CHECK(dm_safe_unlink(db, noextract, &e) == DM_EREFUSE && exists(noextract));
	// a finished extraction's tree is covered before its binaries' pack uploads; the artifact waits
	char tree5[800], art5[800];
	reg_item_file(db, 5, "5.bin", art5, sizeof art5);
	snprintf(tree5, sizeof tree5, "%s/tmp/x5-test", spool);
	dm_mkdir_p(tree5, &e);
	strcat(tree5, "/lib/foo.py");
	{
		char d5[800];
		snprintf(d5, sizeof d5, "%s/tmp/x5-test/lib", spool);
		dm_mkdir_p(d5, &e);
	}
	put_file(tree5, "extracted member");
	CHECK(dm_spool_register(db, tree5, "item", 5, &e) == DM_OK);
	dm_db_run(
		db, "INSERT INTO items(id, source, url, artifact_path) VALUES(5, 's', 'u5', ?)", "s", art5
	);
	dm_db_run(db, "INSERT INTO jobs(stage, ref, status) VALUES('extract', 5, 'done')", "");
	dm_db_run(db, "INSERT INTO binaries(id, sha256, size) VALUES(12, 'cc', 1)", "");
	dm_db_run(db, "INSERT INTO binary_sources(binary, item) VALUES(12, 5)", "");
	dm_cover_pass(db);
	CHECK(uploaded(db, tree5) == 1 && uploaded(db, art5) == 0);
	dm_db_close(db);
}

// #endregion

// #region snapshot loader

// a reaped coredump comes back from its pack: frame positions read from the pack index (rows packed
// before db v7 have none) for every snapshot in the pack, bytes exact, registered for reap again
static void test_snapshot_restore(void) {
	dm_error e;
	dm_db* db = open_fresh("restore");
	char pk[800], ix[900], p7[800], p8[800];
	snprintf(pk, sizeof pk, "%s/out/snap-9-pack-000001.zst", spool);
	snprintf(ix, sizeof ix, "%s.idx.tsv.zst", pk);
	snprintf(p7, sizeof p7, "%s/snap/9/1/noargs/fuel-20.coredump", spool);
	snprintf(p8, sizeof p8, "%s/snap/9/1/noargs/fuel-21.coredump", spool);
	dm_mkdir_p(spool, &e);
	char outd[800];
	snprintf(outd, sizeof outd, "%s/out", spool);
	dm_mkdir_p(outd, &e);
	static uint8_t a[20000], b[3000];
	for (size_t i = 0; i < sizeof a; i++) a[i] = (uint8_t) (i * 7 + (i >> 9));
	for (size_t i = 0; i < sizeof b; i++) b[i] = (uint8_t) (i ^ 0x5a);
	dm_pack* pack;
	uint64_t off, clen;
	CHECK(dm_pack_open(pk, 3, &pack, &e) == DM_OK);
	CHECK(dm_pack_add(pack, "snap-7", a, sizeof a, "x", &off, &clen, &e) == DM_OK);
	CHECK(dm_pack_add(pack, "snap-8", b, sizeof b, "x", &off, &clen, &e) == DM_OK);
	CHECK(dm_pack_seal(pack, &e) == DM_OK);
	dm_db_run(
		db,
		"INSERT INTO shards(id, kind, path, idx_path, status, r2_key) VALUES(3, 'snap', ?, ?, "
		"'uploaded',"
		" 'derived/v1/runs/9/snap/pack-000001.zst')",
		"ss", pk, ix
	);
	dm_db_run(
		db,
		"INSERT INTO snapshots(id, binary, ladder, path, status, pack) VALUES(7, 1, 0, ?, "
		"'priced', 3),"
		" (8, 1, 0, ?, 'priced', 3), (9, 1, 0, ?, 'pending', NULL)",
		"sss", p7, p8, p8
	);

	// reap took the directory too: the resolved check fails, the path is still restorable
	CHECK(!dm_path_inside(dm_root(), p7) && dm_snapshot_path_ok(p7));
	CHECK(!dm_snapshot_path_ok("/etc/hosts") && !dm_snapshot_path_ok(NULL));
	CHECK(!dm_snapshot_path_ok("relative/x.coredump"));
	CHECK(dm_snapshot_restore(db, 7, p7, &e) == DM_OK);
	CHECK(dm_snapshot_path_ok(p7));
	dm_buf got = {0};
	CHECK(
		dm_read_file(p7, &got, 0, &e) == DM_OK && got.n == sizeof a && !memcmp(got.p, a, sizeof a)
	);
	dm_buf_free(&got);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM snapshots WHERE pack_off IS NOT NULL AND pack_clen>0", ""
		) == 2
	);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM spool_files WHERE path=? AND owner_kind='snapshot' AND"
			" owner_id=7 AND uploaded=0 AND reaped=0",
			"s", p7
		) == 1
	);
	// the second one uses the recorded position; a file already there is left alone
	CHECK(dm_snapshot_restore(db, 8, p8, &e) == DM_OK);
	CHECK(
		dm_read_file(p8, &got, 0, &e) == DM_OK && got.n == sizeof b && !memcmp(got.p, b, sizeof b)
	);
	dm_buf_free(&got);
	CHECK(dm_snapshot_restore(db, 7, p7, &e) == DM_OK);
	// never packed, or a path outside the spool: refused, nothing written
	char p9[800];
	snprintf(p9, sizeof p9, "%s/snap/9/1/noargs/fuel-22.coredump", spool);
	CHECK(
		dm_snapshot_restore(db, 9, p9, &e) == DM_EIO && strstr(e.msg, "never packed") && !exists(p9)
	);
	CHECK(dm_snapshot_restore(db, 7, "/tmp/dm-not-spool.coredump", &e) == DM_EREFUSE);
	dm_db_close(db);
}

static void test_snapshot_load(void) {
	dm_error e;
	char p[800];
	snprintf(p, sizeof p, "%s/keep/img.mem", root);
	uint8_t img[3 * DM_PAGE + 100];
	memset(img, 0, sizeof img);
	img[DM_PAGE + 7] = 0xab;
	img[3 * DM_PAGE + 50] = 0xcd;
	FILE* f = fopen(p, "wb");
	fwrite(img, 1, sizeof img, f);
	fclose(f);
	dm_mem m;
	CHECK(dm_snapshot_load(p, &m, &e) == DM_OK);
	CHECK(m.size == 65536 && m.npages == 16);
	CHECK(dm_mem_page(&m, 0) == NULL && dm_mem_page(&m, 2) == NULL);
	const uint8_t *p1 = dm_mem_page(&m, 1), *p3 = dm_mem_page(&m, 3);
	CHECK(p1 && p1[7] == 0xab && p3 && p3[50] == 0xcd && p3[99] == 0 && dm_mem_page(&m, 4) == NULL);
	dm_mem_free(&m);

	snprintf(p, sizeof p, "%s/keep/empty.mem", root);
	put_file(p, "");
	CHECK(dm_snapshot_load(p, &m, &e) == DM_EINVAL);
	snprintf(p, sizeof p, "%s/keep/missing.mem", root);
	CHECK(dm_snapshot_load(p, &m, &e) == DM_EIO);
	// anything else goes to the coredump loader, which refuses garbage
	snprintf(p, sizeof p, "%s/keep/garbage.coredump", root);
	put_file(p, "not a coredump");
	CHECK(dm_snapshot_load(p, &m, &e) != DM_OK);
}

// snapshots priced before the allocator record get one from the alloc stage; the backfill takes the
// largest of each corpus family and every adapter run, never an instantiate image
static void test_alloc_stage(void) {
	dm_error e;
	dm_db* db = open_fresh("alloc");
	char d[800], p1[900], p2[900], p3[900];
	snprintf(d, sizeof d, "%s/keep/alloc-test", root);
	dm_mkdir_p(d, &e);
	snprintf(p1, sizeof p1, "%s/1.mem", d);
	snprintf(p2, sizeof p2, "%s/2.mem", d);
	snprintf(p3, sizeof p3, "%s/3.mem", d);
	static uint8_t img[2 * DM_PAGE];
	img[100] = 1;
	CHECK(dm_write_file(p1, img, sizeof img, &e) == DM_OK);
	dm_db_run(
		db,
		"INSERT INTO binaries(id, sha256, size, family, domain) VALUES (1,'b1',0,5,'images'),"
		" (2,'b2',0,5,'images'), (3,'b3',0,6,'images')",
		""
	);
	dm_db_run(
		db,
		"INSERT INTO snapshots(id, binary, ladder, path, status) VALUES (1,1,0,?,'priced'),"
		" (2,2,0,?,'priced'), (3,3,5,?,'priced'), (4,1,4,NULL,'priced'), (5,1,0,?,'pending')",
		"ssss", p1, p2, p3, p1
	);
	dm_db_run(
		db,
		"INSERT INTO snap_stats(snapshot, json) VALUES (1,'{\"pages\":10}'), (2,'{\"pages\":20}'),"
		" (3,'{\"pages\":5}'), (4,'{\"pages\":1}')",
		""
	);
	CHECK(dm_alloc_backfill(db, 1) == 2);
	CHECK(
		dm_db_i64(db, 0, "SELECT count(*) FROM jobs WHERE stage='alloc' AND ref IN (2, 3)", "") == 2
	);
	CHECK(dm_alloc_backfill(db, 0) == 1);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM jobs WHERE stage='alloc' AND ref=4", "") == 0);
	dm_job j;
	memset(&j, 0, sizeof j);
	j.ref = 1;
	CHECK(dm_alloc_run(NULL, db, &j, &e) == DM_OK);
	char fam[40] = "";
	dm_db_str(
		db, fam, sizeof fam,
		"SELECT json_extract(json, '$.alloc.family') FROM snap_stats WHERE snapshot=1", ""
	);
	CHECK(!strcmp(fam, "none"));
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT json_extract(json, '$.alloc.live_bytes') IS NULL FROM snap_stats"
			" WHERE snapshot=1",
			""
		) == 1
	);
	CHECK(
		dm_db_i64(
			db, -1, "SELECT json_extract(json, '$.pages') FROM snap_stats WHERE snapshot=1", ""
		) == 10
	);
	j.ref = 5;
	CHECK(dm_alloc_run(NULL, db, &j, &e) == DM_EINVAL && strstr(e.msg, "not priced"));
	// a backfilled snapshot is not enqueued again
	dm_db_run(db, "DELETE FROM jobs WHERE stage='alloc'", "");
	CHECK(dm_alloc_backfill(db, 0) == 2);
	dm_db_close(db);
}

// #endregion

// synthetic modules show up as their own line and add nothing to breadth, M9 or M2
static void test_report_synthetic(void) {
	dm_db* db = open_fresh("rep1");
	dm_db_run(
		db,
		"INSERT INTO binaries(id, sha256, size, domain, validation, parse_ok) VALUES"
		"(1,'s1',1,'synthetic',0,1), (2,'s2',1,'synthetic',0,1)",
		""
	);
	dm_db_run(
		db,
		"INSERT INTO runs_dyn(binary, input, determinism, exited, ingress) "
		"VALUES(1,'noargs',1,1,5)",
		""
	);
	dm_db_run(db, "INSERT INTO codegen(binary, json) VALUES(1,'{}')", "");
	dm_db_run(db, "INSERT INTO snapshots(binary, status, validation) VALUES(1,'priced',0)", "");
	dm_buf o = {0};
	CHECK(dm_report_build(db, 0, 0, &o) == DM_OK);
	dm_buf_put(&o, "", 1);
	const char* t = (const char*) o.p;
	CHECK(strstr(t, "distinct hashes 0;"));
	CHECK(strstr(
		t, "synthetic modules (known-answer, never counted as breadth): 2 binaries, 1 priced"
	));
	CHECK(strstr(t, "no data yet: no dynamic run has been recorded"));
	CHECK(strstr(t, "M2 code charge: 0 codegen records"));
	dm_buf_free(&o);
	dm_db_close(db);
}

// #region instantiate images

// memory section (1 page), one active data segment "abc" at 1024: extent one 4 KiB page, no exports
static const uint8_t WASM_DATA[] = {0,    'a',  's',  'm', 1,    0,    0,  0, 5,
									3,    1,    0,    1,   0x0b, 0x0a, 1,  0, 0x41,
									0x80, 0x08, 0x0b, 3,   'a',  'b',  'c'};
// the same memory with no data segment
static const uint8_t WASM_NODATA[] = {0, 'a', 's', 'm', 1, 0, 0, 0, 5, 3, 1, 0, 1};
// memory64 with 262,145 initial pages (just over 16 GiB) and 4 bytes of data at 0
static const uint8_t WASM_HUGE64[] = {0, 'a',  's', 'm',  1,    0,    0,    0,    5,
									  5, 1,    4,   0x81, 0x80, 0x10, 0x0b, 0x0a, 1,
									  0, 0x42, 0,   0x0b, 4,    'a',  'b',  'c',  'd'};

// a WASI command (exports _start and memory) carrying the same data segment
static const uint8_t WASM_CMD[] = {0,    'a',  's',  'm', 1,   0,    0,    0,    1,   4,   1,
								   0x60, 0,    0,    3,   2,   1,    0,    5,    3,   1,   0,
								   1,    7,    0x13, 2,   6,   '_',  's',  't',  'a', 'r', 't',
								   0,    0,    6,    'm', 'e', 'm',  'o',  'r',  'y', 2,   0,
								   0x0a, 4,    1,    2,   0,   0x0b, 0x0b, 0x0a, 1,   0,   0x41,
								   0x80, 0x08, 0x0b, 3,   'x', 'y',  'z'};

static int64_t add_module_as(
	dm_db* db, const void* bytes, size_t n, const char* domain, int validation
) {
	char sha[65], path[800], dir[800];
	dm_error e;
	dm_sha256_hex(bytes, n, sha);
	dm_bin_path(path, sizeof path, sha);
	snprintf(dir, sizeof dir, "%s/bin/%.2s", spool, sha);
	CHECK(dm_mkdir_p(dir, &e) == DM_OK && dm_write_file(path, bytes, n, &e) == DM_OK);
	dm_db_run(
		db,
		"INSERT INTO binaries(sha256, size, domain, path, validation, stage, status)"
		" VALUES(?,?,?,?,?,'static','pending')",
		"slssi", sha, (int64_t) n, domain, path, validation
	);
	int64_t id = dm_db_last_id(db);
	dm_job_enqueue(db, "static", id);
	return id;
}

static int64_t add_module(dm_db* db, const void* bytes, size_t n) {
	return add_module_as(db, bytes, n, "mixed", 0);
}

static void run_stages(dm_db* db, const char* dbp) {
	dm_error e;
	dm_set_put(db, "stages", "static,price", &e);
	dm_set_put(db, "mem_cap", "1M", &e); // below any job's need: a lone job still runs
	dm_sched* s = dm_sched_new(dbp);
	dm_stages_register(s);
	for (int i = 0; i < 300; i++) {
		dm_sched_tick(s, db);
		dm_sched_wait_idle(s, 20);
		dm_cfg c;
		dm_cfg_load(db, &c);
		dm_shard_flush(db, &c, 1, 1);
		if (dm_db_i64(
				db, 0,
				"SELECT count(*) FROM jobs WHERE stage IN ('static','price') AND status IN"
				" ('pending','running') AND attempts=0",
				""
			) == 0)
			break;
	}
	dm_sched_free(s);
}

// every binary that parses gets one priced instantiate image; a ladder root can name it as parent
static void test_init_images(void) {
	dm_error e;
	char dbp[800];
	snprintf(dbp, sizeof dbp, "%s/state/init1.db", root);
	dm_db* db = open_fresh("init1");
	(void) e;
	int64_t a = add_module(db, WASM_DATA, sizeof WASM_DATA);
	int64_t b = add_module(db, WASM_NODATA, sizeof WASM_NODATA);
	int64_t g = add_module(db, WASM_CMD, sizeof WASM_CMD);
	static const uint8_t junk[] = {0, 'a', 's', 'm', 9, 9, 9, 9, 1, 2, 3};
	int64_t bad = add_module(db, junk, sizeof junk);
	int64_t huge = add_module(db, WASM_HUGE64, sizeof WASM_HUGE64);
	run_stages(db, dbp);

	// above dm_static_init_image's 16 GiB limit: parsed, but no image job that could only fail
	CHECK(dm_db_i64(db, 0, "SELECT parse_ok FROM binaries WHERE id=?", "l", huge) == 1);
	CHECK(
		dm_db_i64(db, 0, "SELECT count(*) FROM snapshots WHERE binary=? AND ladder=4", "l", huge) ==
		0
	);

	CHECK(
		dm_db_i64(db, 0, "SELECT count(*) FROM snapshots WHERE binary=? AND ladder=4", "l", a) == 1
	);
	CHECK(
		dm_db_i64(db, 0, "SELECT count(*) FROM snapshots WHERE binary=? AND ladder=4", "l", b) == 0
	);
	CHECK(
		dm_db_i64(db, 0, "SELECT count(*) FROM snapshots WHERE binary=? AND ladder=4", "l", bad) ==
		0
	);
	// a runnable binary is covered too, and its dyn job is queued after the image exists
	CHECK(
		dm_db_i64(db, 0, "SELECT count(*) FROM snapshots WHERE binary=? AND ladder=4", "l", g) == 1
	);
	CHECK(dm_db_i64(db, 0, "SELECT runnable FROM binaries WHERE id=?", "l", g) == 1);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM jobs WHERE stage='dyn' AND ref=?", "l", g) == 1);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM jobs WHERE stage='dyn' AND ref=?", "l", a) == 0);
	// a second static run adds nothing
	CHECK(dm_init_snapshot_enqueue(db, a, 1) == 0);
	CHECK(dm_init_snapshot_enqueue(db, a, DM_INIT_MAX_PAGES + 1) == 0);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM events WHERE msg LIKE '%instantiate image of%above the cap%'", ""
		) == 1
	);

	int64_t sa = dm_db_i64(db, 0, "SELECT id FROM snapshots WHERE binary=? AND ladder=4", "l", a);
	CHECK(dm_db_i64(db, 0, "SELECT status='priced' FROM snapshots WHERE id=?", "l", sa) == 1);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM snap_stats WHERE snapshot=?", "l", sa) == 1);
	CHECK(
		dm_db_i64(db, 0, "SELECT count(*) FROM jobs WHERE stage='snappack' AND ref=?", "l", sa) == 0
	);
	CHECK(
		dm_db_i64(db, 0, "SELECT status='done' FROM jobs WHERE stage='price' AND ref=?", "l", sa) ==
		1
	);
	CHECK(
		dm_db_i64(db, 0, "SELECT rows FROM shards WHERE kind='rows' ORDER BY id LIMIT 1", "") >= 1
	);

	char p[900];
	snprintf(p, sizeof p, "%s/keep/init-rows/%lld.bin", root, (long long) sa);
	dm_buf raw = {0};
	CHECK(dm_read_file(p, &raw, 1 << 20, NULL) == DM_OK && raw.n == 24 + sizeof(dm_row));
	if (raw.n == 24 + sizeof(dm_row)) {
		dm_row r;
		memcpy(&r, raw.p + 24, sizeof r);
		CHECK(r.bin_id == (uint64_t) a && r.snap_id == 0 && r.page == 0);
		CHECK((r.flags & DM_ROW_INIT) && !(r.flags & DM_ROW_PARENT));
	}
	dm_buf_free(&raw);
	// nothing in the directory the analysis reads
	snprintf(p, sizeof p, "%s/keep/rows/%lld.bin", root, (long long) sa);
	CHECK(access(p, F_OK) != 0);

	// a child of the image does not wait for the image's own job
	dm_db_run(db, "UPDATE jobs SET status='failed' WHERE stage='price' AND ref=?", "l", sa);
	uint8_t mem[2 * DM_PAGE] = {0};
	mem[1024] = 'a';
	mem[DM_PAGE + 5] = 9;
	snprintf(p, sizeof p, "%s/keep/child.mem", root);
	FILE* f = fopen(p, "wb");
	CHECK(f != NULL);
	if (f) {
		fwrite(mem, 1, sizeof mem, f);
		fclose(f);
	}
	dm_db_run(
		db,
		"INSERT INTO snapshots(binary, run_dyn, ladder, parent, path, status) "
		"VALUES(?,1,0,?,?,'pending')",
		"lls", a, sa, p
	);
	int64_t child = dm_db_last_id(db);
	dm_job_enqueue(db, "price", child);
	run_stages(db, dbp);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT status='done' FROM jobs WHERE stage='price' AND ref=?", "l", child
		) == 1
	);
	snprintf(p, sizeof p, "%s/keep/rows/%lld.bin", root, (long long) child);
	CHECK(dm_read_file(p, &raw, 1 << 20, NULL) == DM_OK && raw.n >= 24 + sizeof(dm_row));
	if (raw.n >= 24 + sizeof(dm_row)) {
		dm_row r;
		memcpy(&r, raw.p + 24, sizeof r);
		CHECK(
			r.snap_id == (uint32_t) child && !(r.flags & DM_ROW_INIT) && (r.flags & DM_ROW_PARENT)
		);
	}
	dm_buf_free(&raw);
	// the image stays out of the analysis inputs and the live-heap counts
	CHECK(dm_analysis_inputs(db, &e) == DM_OK);
	snprintf(p, sizeof p, "%s/keep/snap_stats.jsonl", root);
	dm_buf js = {0};
	CHECK(dm_read_file(p, &js, 1 << 20, NULL) == DM_OK);
	dm_buf_put(&js, "", 1);
	char want[40];
	snprintf(want, sizeof want, "\"snap\":%lld,", (long long) sa);
	CHECK(strstr((const char*) js.p, want) == NULL);
	snprintf(want, sizeof want, "\"snap\":%lld,", (long long) child);
	CHECK(strstr((const char*) js.p, want) != NULL);
	dm_buf_free(&js);
	dm_db_close(db);
}

// a static job whose binaries write fails is not done: it retries, and the retry records the
// minhash and the family
static void test_static_write_failure(void) {
	char dbp[800];
	snprintf(dbp, sizeof dbp, "%s/state/swf.db", root);
	dm_db* db = open_fresh("swf");
	uint8_t mod[sizeof WASM_DATA];
	memcpy(mod, WASM_DATA, sizeof mod);
	mod[sizeof mod - 1] = 'w';
	int64_t id = add_module_as(db, mod, sizeof mod, "mixed", 0);
	dm_db_run(
		db,
		"CREATE TRIGGER swf BEFORE UPDATE OF minhash ON binaries BEGIN SELECT RAISE(ABORT, 'busy');"
		" END",
		""
	);
	run_stages(db, dbp);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM jobs WHERE stage='static' AND ref=? AND status='done'",
			"l", id
		) == 0
	);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM jobs WHERE stage='static' AND ref=? AND error LIKE"
			" '%cannot record%'",
			"l", id
		) == 1
	);
	CHECK(dm_db_i64(db, 0, "SELECT family IS NULL FROM binaries WHERE id=?", "l", id) == 1);
	dm_db_run(db, "DROP TRIGGER swf", "");
	dm_db_run(db, "UPDATE jobs SET next_try=0 WHERE stage='static'", "");
	run_stages(db, dbp);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT status='done' FROM jobs WHERE stage='static' AND ref=?", "l", id
		) == 1
	);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT minhash IS NOT NULL AND family IS NOT NULL FROM binaries WHERE id=?",
			"l", id
		) == 1
	);
	dm_db_close(db);
}

// real-corpus images go to init-rows, validation-group ones to init-rows-validation, synthetic ones
// to init-rows-synthetic
static void test_init_rows_routing(void) {
	char dbp[800], p[900];
	snprintf(dbp, sizeof dbp, "%s/state/init2.db", root);
	dm_db* db = open_fresh("init2");
	// snapshot ids that no earlier test's raw rows file shares in this root
	dm_db_run(
		db, "INSERT INTO snapshots(id, binary, ladder, status) VALUES(5000, 0, 0, 'gone')", ""
	);
	uint8_t vmod[sizeof WASM_DATA], smod[sizeof WASM_DATA];
	memcpy(vmod, WASM_DATA, sizeof vmod);
	memcpy(smod, WASM_DATA, sizeof smod);
	vmod[sizeof vmod - 1] = 'v';
	smod[sizeof smod - 1] = 's';
	int64_t real = add_module_as(db, WASM_DATA, sizeof WASM_DATA, "mixed", 0);
	int64_t val = add_module_as(db, vmod, sizeof vmod, "mixed", 1);
	int64_t syn = add_module_as(db, smod, sizeof smod, "synthetic", 0);
	run_stages(db, dbp);
	const char* dirs[3] = {"init-rows", "init-rows-validation", "init-rows-synthetic"};
	int64_t bins[3] = {real, val, syn};
	for (int b = 0; b < 3; b++) {
		int64_t sn =
			dm_db_i64(db, 0, "SELECT id FROM snapshots WHERE binary=? AND ladder=4", "l", bins[b]);
		CHECK(sn > 0);
		CHECK(dm_db_i64(db, 0, "SELECT status='priced' FROM snapshots WHERE id=?", "l", sn) == 1);
		for (int d = 0; d < 3; d++) {
			snprintf(p, sizeof p, "%s/keep/%s/%lld.bin", root, dirs[d], (long long) sn);
			CHECK((access(p, F_OK) == 0) == (d == b));
		}
	}
	// a capture (ladder 6) on a validation binary is priced as training, into rows-capture
	int64_t vimg =
		dm_db_i64(db, 0, "SELECT id FROM snapshots WHERE binary=? AND ladder=4", "l", val);
	uint8_t mem[2 * DM_PAGE] = {0};
	mem[DM_PAGE + 7] = 3;
	snprintf(p, sizeof p, "%s/keep/capture.mem", root);
	CHECK(dm_write_file(p, mem, sizeof mem, NULL) == DM_OK);
	dm_db_run(
		db,
		"INSERT INTO snapshots(binary, run_dyn, ladder, parent, path, status)"
		" VALUES(?,0,6,?,?,'pending')",
		"lls", val, vimg, p
	);
	int64_t cap = dm_db_last_id(db);
	dm_job_enqueue(db, "price", cap);
	run_stages(db, dbp);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT status='done' FROM jobs WHERE stage='price' AND ref=?", "l", cap
		) == 1
	);
	snprintf(p, sizeof p, "%s/keep/rows-capture/%lld.bin", root, (long long) cap);
	CHECK(access(p, F_OK) == 0);
	snprintf(p, sizeof p, "%s/keep/rows-validation/%lld.bin", root, (long long) cap);
	CHECK(access(p, F_OK) != 0);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM jobs WHERE stage='m13' AND ref=?", "l", cap) == 1);
	dm_db_close(db);
}

// #endregion

// #region discovery record

static void test_discovery_record(void) {
	dm_db* db = open_fresh("disc1");
	char p[900], d[900];
	snprintf(d, sizeof d, "%s/keep/discovery/lab", root);
	dm_mkdir_p(d, NULL);
	CHECK(dm_discovery_record(db, 0) == 0);
	snprintf(p, sizeof p, "%s/keep/discovery/last.json", root);
	put_file(p, "{\"epoch\":3,\"evaluated\":900,\"last_improvement_at\":5}\n");
	snprintf(p, sizeof p, "%s/keep/discovery/lab/last.json", root);
	put_file(p, "{\"epoch\":2,\"evaluated\":10}\n");
	CHECK(dm_discovery_record(db, 0) == 1 && dm_discovery_record(db, 0) == 1);
	CHECK(dm_discovery_record(db, 1) == 1);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM discovery", "") == 2);
	CHECK(dm_db_i64(db, 0, "SELECT max(epoch) FROM discovery", "") == 3);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM discovery WHERE epoch=-2 AND json LIKE '%\"evaluated\":10%'", ""
		) == 1
	);
	snprintf(p, sizeof p, "%s/keep/discovery/last.json", root);
	put_file(p, "not json");
	CHECK(dm_discovery_record(db, 0) == 0);
	put_file(p, "{\"epoch\":0}");
	CHECK(dm_discovery_record(db, 0) == 0);
	dm_buf o = {0};
	CHECK(dm_report_build(db, 0, 0, &o) == DM_OK);
	dm_buf_put(&o, "", 1);
	CHECK(strstr((const char*) o.p, "1 discovery epochs"));
	dm_buf_free(&o);
	dm_db_close(db);
}

// #endregion

// #region frozen test and mixed families

static void test_frozen_mixed(void) {
	dm_db* db = open_fresh("mix1");
	dm_db_run(
		db,
		"INSERT INTO families(id, root_binary, size, split, mixed) VALUES(1,1,1,2,0), (2,2,1,2,1)",
		""
	);
	dm_db_run(
		db,
		"INSERT INTO binaries(id, sha256, size, domain, validation, family, split, parse_ok) VALUES"
		"(1,'m1',1,'mixed',0,1,2,1), (2,'m2',1,'mixed',0,2,2,1)",
		""
	);
	dm_db_run(
		db,
		"INSERT INTO bstat(binary, init_pages, zero_pages, data_pages) VALUES(1,10,5,3), "
		"(2,10,4,2)",
		""
	);
	dm_buf o = {0}, f = {0};
	CHECK(dm_report_build(db, 0, 0, &o) == DM_OK && dm_report_build(db, 0, 1, &f) == DM_OK);
	dm_buf_put(&o, "", 1);
	dm_buf_put(&f, "", 1);
	CHECK(strstr((const char*) o.p, "over 0 families"));
	CHECK(
		strstr((const char*) f.p, "over 1 families") &&
		!strstr((const char*) f.p, "over 2 families")
	);
	dm_buf_free(&o);
	dm_buf_free(&f);
	// a placeholder binary (no module) is not counted in the validation total
	dm_db_run(
		db,
		"INSERT INTO binaries(id, sha256, size, domain, validation, parse_ok) VALUES"
		"(10,'v1',0,'mixed',1,0), (11,'v2',5,'mixed',1,1)",
		""
	);
	dm_buf r = {0};
	CHECK(dm_report_build(db, 0, 0, &r) == DM_OK);
	dm_buf_put(&r, "", 1);
	CHECK(strstr((const char*) r.p, "never trained on): 1 binaries"));
	dm_buf_free(&r);
	// the mixed list reaches the analysis lane
	CHECK(dm_analysis_inputs(db, NULL) == DM_OK);
	char p[900];
	snprintf(p, sizeof p, "%s/keep/mixed_families.txt", root);
	dm_buf m = {0};
	CHECK(dm_read_file(p, &m, 4096, NULL) == DM_OK && m.n == 2 && m.p[0] == '2');
	dm_buf_free(&m);
	dm_db_close(db);
}

// #endregion

// #region workload quality

static void add_run(
	dm_db* db, int64_t bin, const char* input, int nsnaps, int exited, int64_t fuel_lo,
	int64_t fuel_hi, int64_t pages, int env, int det
) {
	dm_db_run(
		db,
		"INSERT INTO runs_dyn(binary, input, nsnaps, exited, fuel_lo, fuel_hi, pages_changed, "
		"env_mask,"
		" determinism, ingress) VALUES(?,?,?,?,?,?,?,?,?,0)",
		"lsiillli"
		"i",
		bin, input, nsnaps, exited, fuel_lo, fuel_hi, pages, env, det
	);
}

// the level is stored per run and per binary and follows the settings when recomputed
static void test_quality(void) {
	dm_error e;
	dm_db* db = open_fresh("q1");
	for (int i = 1; i <= 7; i++)
		dm_db_run(
			db,
			"INSERT INTO binaries(id, sha256, size, domain, validation, runnable, family, parse_ok)"
			" VALUES(?,?,10,'mixed',0,1,?,1)",
			"isi", i,
			i == 1   ? "q-a"
			: i == 2 ? "q-b"
			: i == 3 ? "q-c"
			: i == 4 ? "q-d"
			: i == 5 ? "q-e"
			: i == 6 ? "q-f"
					 : "q-g",
			i
		);
	dm_db_run(db, "UPDATE binaries SET validation=1 WHERE id IN (6,7)", "");
	// 1 static only; 2 an image only; 3 a startup run and a deep run; 4 a middle run; 5 no
	// snapshot; 6 imported
	dm_db_run(
		db, "INSERT INTO snapshots(id, binary, ladder, status) VALUES(10, 2, 4, 'priced')", ""
	);
	add_run(db, 3, "noargs", 3, 1, 1 << 21, 1 << 22, 4, 0, 1);
	add_run(db, 3, "stdin-bin", 9, 0, 1 << 27, 1 << 27, 900, 0, 1);
	add_run(db, 4, "noargs", 5, 0, 1 << 25, 1 << 25, 300, 2, 0);
	add_run(db, 5, "noargs", 0, 1, 0, 1 << 20, -1, 6, -1);
	dm_db_run(
		db,
		"INSERT INTO snapshots(id, binary, ladder, status, validation) VALUES(11, 6, 3, 'priced', "
		"1)",
		""
	);
	CHECK(dm_q_requalify(db, NULL, NULL, &e) == DM_OK);
	CHECK(dm_db_i64(db, -1, "SELECT q FROM binaries WHERE id=1", "") == 0);
	CHECK(dm_db_i64(db, -1, "SELECT q FROM binaries WHERE id=2", "") == 1);
	CHECK(dm_db_i64(db, -1, "SELECT q FROM binaries WHERE id=3", "") == 3);
	CHECK(dm_db_i64(db, -1, "SELECT q FROM binaries WHERE id=4", "") == 2);
	CHECK(dm_db_i64(db, -1, "SELECT q FROM binaries WHERE id=5", "") == 1);
	CHECK(dm_db_i64(db, -1, "SELECT q FROM binaries WHERE id=6", "") == 5);
	CHECK(dm_db_i64(db, -1, "SELECT q FROM runs_dyn WHERE binary=3 AND input='noargs'", "") == 2);
	CHECK(
		dm_db_i64(db, -1, "SELECT q FROM runs_dyn WHERE binary=3 AND input='stdin-bin'", "") == 3
	);
	CHECK(dm_db_i64(db, -1, "SELECT q FROM runs_dyn WHERE binary=5", "") == 1);

	// a lower q3_fuel promotes the middle run; requalify only reads stored fields
	CHECK(dm_set_put(db, "q3_fuel", "1000000", &e) == DM_OK);
	int64_t runs = 0, bins = 0;
	CHECK(dm_q_requalify(db, &runs, &bins, &e) == DM_OK && runs == 4 && bins >= 6);
	CHECK(dm_db_i64(db, -1, "SELECT q FROM binaries WHERE id=4", "") == 3);
	CHECK(dm_db_i64(db, -1, "SELECT q FROM runs_dyn WHERE binary=3 AND input='noargs'", "") == 2);
	CHECK(dm_set_put(db, "q3_pages", "1000", &e) == DM_OK);
	CHECK(dm_q_requalify(db, NULL, NULL, &e) == DM_OK);
	CHECK(dm_db_i64(db, -1, "SELECT q FROM binaries WHERE id=3", "") == 2);
	CHECK(
		dm_db_i64(db, 0, "SELECT count(*) FROM events WHERE msg LIKE 'requalified 4 runs%'", "") ==
		3
	);
	CHECK(
		dm_set_put(db, "q3_fuel", "67108864", &e) == DM_OK &&
		dm_set_put(db, "q3_pages", "256", &e) == DM_OK
	);
	CHECK(dm_set_put(db, "q2_fuel", "0", &e) == DM_EINVAL);
	CHECK(dm_q_requalify(db, NULL, NULL, &e) == DM_OK);

	// the level reaches the analysis inputs
	dm_db_run(
		db,
		"INSERT INTO snapshots(id, binary, ladder, status, validation) VALUES(12, 3, 0, 'priced', "
		"0)",
		""
	);
	dm_db_run(db, "INSERT INTO snap_stats(snapshot, json) VALUES(12, '{\"pages\":4}')", "");
	CHECK(dm_analysis_inputs(db, &e) == DM_OK);
	char p[900];
	snprintf(p, sizeof p, "%s/keep/snap_stats.jsonl", root);
	dm_buf js = {0};
	CHECK(dm_read_file(p, &js, 1 << 20, NULL) == DM_OK);
	dm_buf_put(&js, "", 1);
	CHECK(strstr((const char*) js.p, "\"snap\":12,") && strstr((const char*) js.p, "\"q\":3,"));
	dm_buf_free(&js);

	// the report counts executable families per level, the Q2 split, the validation group and the E
	// classes
	dm_buf o = {0};
	CHECK(dm_report_build(db, 0, 0, &o) == DM_OK);
	const char* t = (const char*) o.p;
	CHECK(strstr(t, "## Workload quality (Q)"));
	CHECK(strstr(t, "- Q3: 1 | 1 | 1 | 1 | "));
	CHECK(strstr(t, "- Q2: 1 | 1 | 1 | 0 | no snapshots"));
	CHECK(strstr(t, "- Q1: 2 | 2 | 2 | 0 | no snapshots"));
	CHECK(strstr(t, "Q2 runs: 2, of which 1 are startup paths and 1 lie between Q2 and Q3."));
	CHECK(strstr(t, "Headline figures (Q3 and above): 1 executable families, 1 priced snapshots."));
	CHECK(strstr(
		t, "Validation group, by Q (binaries | priced snapshots):\n- Q0: 1 | 0\n- Q5: 1 | 1\n"
	));
	CHECK(strstr(t, "- E = 0: 1 binaries, 2 runs; replay matched 2, differed 0, not run 0"));
	CHECK(strstr(t, "- E > 0: 2 binaries, 2 runs; replay matched 0, differed 1, not run 1"));
	CHECK(strstr(t, "E > 0 imports (binaries): random_get 0, clock_time_get 2, poll_oneoff 1"));
	dm_buf_free(&o);
	dm_db_close(db);
}

// stage code sets Q1 for an instantiate image alone, and the dyn JSON carries the observed fields
static void test_quality_stages(void) {
	char dbp[800], p[900];
	snprintf(dbp, sizeof dbp, "%s/state/q2.db", root);
	dm_db* db = open_fresh("q2");
	int64_t a = add_module(db, WASM_DATA, sizeof WASM_DATA);
	int64_t b = add_module(db, WASM_NODATA, sizeof WASM_NODATA);
	run_stages(db, dbp);
	CHECK(dm_db_i64(db, -1, "SELECT q FROM binaries WHERE id=?", "l", a) == 1);
	CHECK(dm_db_i64(db, -1, "SELECT q FROM binaries WHERE id=?", "l", b) == 0);

	dm_dyn_result r;
	memset(&r, 0, sizeof r);
	snprintf(r.input, sizeof r.input, "noargs");
	r.exited = 1;
	dm_dyn_obs o = {
		.stdout_bytes = 6, .stderr_bytes = 0, .fuel_lo = 1 << 21, .fuel_hi = 1 << 22, .env_mask = 2
	};
	dm_buf js = {0};
	CHECK(dm_q_result_json(&r, &o, 17, 2, &js) == DM_OK);
	cJSON* j = cJSON_Parse((const char*) js.p);
	CHECK(j != NULL);
	if (j) {
		CHECK(cJSON_GetObjectItemCaseSensitive(j, "stdout_bytes")->valuedouble == 6);
		CHECK(cJSON_GetObjectItemCaseSensitive(j, "fuel_hi")->valuedouble == (double) (1 << 22));
		CHECK(cJSON_GetObjectItemCaseSensitive(j, "pages_changed")->valuedouble == 17);
		CHECK(cJSON_GetObjectItemCaseSensitive(j, "q")->valueint == 2);
		CHECK(cJSON_GetObjectItemCaseSensitive(j, "exited")->type == cJSON_True);
		cJSON_Delete(j);
	}
	dm_buf_free(&js);

	// pages changed against the module's own image: page 0 keeps its "abc" at 1024, pages 1 and 4
	// are new
	char mod[900];
	CHECK(dm_db_str(db, mod, sizeof mod, "SELECT path FROM binaries WHERE id=?", "l", a) == 0);
	static uint8_t mem[16 * DM_PAGE];
	memset(mem, 0, sizeof mem);
	memcpy(mem + 1024, "abc", 3);
	mem[1 * DM_PAGE + 9] = 1;
	mem[4 * DM_PAGE + 9] = 1;
	snprintf(p, sizeof p, "%s/keep/q-chg.mem", root);
	FILE* f = fopen(p, "wb");
	CHECK(f != NULL);
	if (f) {
		fwrite(mem, 1, sizeof mem, f);
		fclose(f);
	}
	CHECK(dm_q_pages_changed(mod, p) == 2);
	mem[1024] = 'z';
	f = fopen(p, "wb");
	if (f) {
		fwrite(mem, 1, sizeof mem, f);
		fclose(f);
	}
	CHECK(dm_q_pages_changed(mod, p) == 3);
	CHECK(dm_q_pages_changed(mod, "/nonexistent/snap.mem") == -1);
	dm_db_close(db);
}

static double num(const cJSON* o, const char* a, const char* b) {
	const cJSON* x = cJSON_GetObjectItemCaseSensitive(o, a);
	if (b) x = cJSON_GetObjectItemCaseSensitive(x, b);
	return cJSON_IsNumber(x) ? x->valuedouble : -12345;
}

// the analysis inputs carry each snapshot's parent and chain root, and keep/domains.tsv maps family
// to domain
static cJSON* jsonl_line(const char* text, int64_t snap) {
	char want[40];
	snprintf(want, sizeof want, "\"snap\":%lld,", (long long) snap);
	const char* at = strstr(text, want);
	if (!at) return NULL;
	const char* b = at;
	while (b > text && b[-1] != '\n') b--;
	const char* e = strchr(at, '\n');
	char* line = strndup(b, e ? (size_t) (e - b) : strlen(b));
	cJSON* j = cJSON_Parse(line);
	free(line);
	return j;
}

static void test_analysis_inputs_links(void) {
	dm_db* db = open_fresh("chain1");
	dm_error e;
	int fam[] = {1, 1, 1, 2, 3, 4};
	const char* dom[] = {"text", "text", "images", "images", "text", "synthetic"};
	for (int i = 0; i < 6; i++)
		dm_db_run(
			db,
			"INSERT INTO binaries(id, sha256, size, domain, validation, family, parse_ok) "
			"VALUES(?,?,10,?,?,?,1)",
			"issii", i + 1,
			i == 0   ? "c-a"
			: i == 1 ? "c-b"
			: i == 2 ? "c-c"
			: i == 3 ? "c-d"
			: i == 4 ? "c-e"
					 : "c-f",
			dom[i], i == 4, fam[i]
		);
	// binary 1: the image (20), two inputs with chains 21 -> 22 and 23 -> 24 (and a replay under
	// 24)
	dm_db_run(
		db,
		"INSERT INTO snapshots(id, binary, ladder, parent, status) VALUES(20,1,4,NULL,'priced'),"
		"(21,1,0,20,'priced'),(22,1,0,21,'priced'),(23,1,0,20,'priced'),(24,1,0,23,'priced'),(25,1,"
		"2,24,'priced'),"
		"(26,2,0,0,'priced')",
		""
	);
	for (int id = 20; id <= 26; id++)
		dm_db_run(db, "INSERT INTO snap_stats(snapshot, json) VALUES(?, '{\"pages\":1}')", "i", id);
	CHECK(dm_analysis_inputs(db, &e) == DM_OK);
	char p[900];
	snprintf(p, sizeof p, "%s/keep/snap_stats.jsonl", root);
	dm_buf js = {0};
	CHECK(dm_read_file(p, &js, 1 << 20, NULL) == DM_OK);
	dm_buf_put(&js, "", 1);
	const char* t = (const char*) js.p;
	CHECK(jsonl_line(t, 20) == NULL);
	int64_t want_parent[] = {0, 21, 0, 23, 24, 0}, want_chain[] = {21, 21, 23, 23, 23, 26};
	for (int i = 0; i < 6; i++) {
		cJSON* l = jsonl_line(t, 21 + i);
		CHECK(l != NULL);
		if (!l) continue;
		CHECK((int64_t) num(l, "parent", NULL) == want_parent[i]);
		CHECK((int64_t) num(l, "chain", NULL) == want_chain[i]);
		CHECK(num(l, "bin_id", NULL) == (i == 5 ? 2 : 1));
		cJSON_Delete(l);
	}
	dm_buf_free(&js);

	// one domain per family, most common first; validation and synthetic binaries stay out of the
	// real file
	snprintf(p, sizeof p, "%s/keep/domains.tsv", root);
	dm_buf d = {0};
	CHECK(dm_read_file(p, &d, 1 << 20, NULL) == DM_OK);
	CHECK(
		d.n == strlen("1\ttext-processing\n2\timages\n") &&
		!memcmp(d.p, "1\ttext-processing\n2\timages\n", d.n)
	);
	dm_buf_free(&d);
	CHECK(dm_analysis_inputs_synthetic(db, &e) == DM_OK);
	snprintf(p, sizeof p, "%s/keep/synthetic/domains.tsv", root);
	CHECK(
		dm_read_file(p, &d, 1 << 20, NULL) == DM_OK && d.n == strlen("4\tsynthetic\n") &&
		!memcmp(d.p, "4\tsynthetic\n", d.n)
	);
	dm_buf_free(&d);
	dm_db_close(db);
}

// R7 and R9: a stats line names its ladder, an adapter snapshot's line names its workload family,
// and domains.tsv gives one name to a domain the corpus spells twice and leaves mixed families out
static void test_analysis_inputs_ladder_domains(void) {
	dm_db* db = open_fresh("chain2");
	dm_error e;
	// families: 10 image, 11 xml (one xml-data binary beside two xml), 12 only mixed, 13 mixed and
	// text
	const char* dom[] = {"image", "xml", "xml", "xml-data", "mixed", "mixed", "text", "images"};
	int fam[] = {10, 11, 11, 11, 12, 13, 13, 14};
	for (int i = 0; i < 8; i++) {
		char sha[16];
		snprintf(sha, sizeof sha, "d-%d", i);
		dm_db_run(
			db,
			"INSERT INTO binaries(id, sha256, size, domain, validation, family, parse_ok) "
			"VALUES(?,?,10,?,0,?,1)",
			"issi", i + 1, sha, dom[i], fam[i]
		);
	}
	// snapshot 30 is a corpus run, 31 an adapter run of binary 8 in workload family wfx, 32 an
	// adapter run of a workload with no row in the workloads table
	dm_db_run(
		db,
		"INSERT INTO snapshots(id, binary, ladder, run_dyn, status) VALUES(30,1,0,NULL,'priced'),"
		"(31,8,5,500,'priced'),(32,8,5,501,'priced')",
		""
	);
	dm_db_run(
		db,
		"INSERT INTO workloads(id, adapter, run_dyn, binary, wfamily) VALUES(1, 'a', 500, 8, "
		"'wfx')",
		""
	);
	for (int id = 30; id <= 32; id++)
		dm_db_run(db, "INSERT INTO snap_stats(snapshot, json) VALUES(?, '{\"pages\":1}')", "i", id);
	CHECK(dm_analysis_inputs(db, &e) == DM_OK);
	char p[900];
	snprintf(p, sizeof p, "%s/keep/snap_stats.jsonl", root);
	dm_buf js = {0};
	CHECK(dm_read_file(p, &js, 1 << 20, NULL) == DM_OK);
	dm_buf_put(&js, "", 1);
	const char* t = (const char*) js.p;
	cJSON *l30 = jsonl_line(t, 30), *l31 = jsonl_line(t, 31), *l32 = jsonl_line(t, 32);
	CHECK(l30 && l31 && l32);
	if (l30 && l31 && l32) {
		CHECK(num(l30, "ladder", NULL) == 0 && !cJSON_GetObjectItem(l30, "wfamily"));
		CHECK(num(l31, "ladder", NULL) == 5);
		CHECK(
			cJSON_IsString(cJSON_GetObjectItem(l31, "wfamily")) &&
			!strcmp(cJSON_GetObjectItem(l31, "wfamily")->valuestring, "wfx")
		);
		CHECK(num(l32, "ladder", NULL) == 5 && !cJSON_GetObjectItem(l32, "wfamily"));
	}
	cJSON_Delete(l30);
	cJSON_Delete(l31);
	cJSON_Delete(l32);
	dm_buf_free(&js);
	const char* want = "10\timages\n11\txml-data\n13\ttext-processing\n14\timages\n";
	snprintf(p, sizeof p, "%s/keep/domains.tsv", root);
	dm_buf d = {0};
	CHECK(dm_read_file(p, &d, 1 << 20, NULL) == DM_OK);
	CHECK(d.n == strlen(want) && !memcmp(d.p, want, d.n));
	dm_buf_free(&d);
	dm_db_close(db);
}

// #endregion

// #region checkpoints

static void put_at(const char* rel, const char* text) {
	char p[900];
	snprintf(p, sizeof p, "%s/%s", root, rel);
	put_file(p, text);
}

static const char* CATALOG_A =
	"{\"schema\":1,\"epoch\":4,\"programs\":[{\"program\":\"a\",\"gain_val\":100},"
	"{\"program\":\"b\",\"gain_val\":250}]}";
static const char* CATALOG_B =
	"{\"schema\":1,\"epoch\":9,\"programs\":[{\"program\":\"a\",\"gain_val\":100},"
	"{\"program\":\"b\",\"gain_val\":250},{\"program\":\"c\",\"gain_val\":650}]}";

static cJSON* read_ck(int hours) {
	char p[900];
	snprintf(p, sizeof p, "%s/reports/checkpoint-%dh.json", root, hours);
	dm_buf b = {0};
	cJSON* j = dm_read_file(p, &b, 64 << 20, NULL) == DM_OK ? cJSON_Parse((const char*) b.p) : NULL;
	dm_buf_free(&b);
	return j;
}

// the daemon's uptime counter and the 6/24/72/168 hour epochs, driven by a fake clock (the uptime
// value)
static void test_checkpoints(void) {
	dm_db* db = open_fresh("ck1");
	dm_error e;
	char p[900];
	dm_db_run(db, "INSERT INTO runs(label, started) VALUES('default', 1)", "");
	const int run = 1;
	// state the checkpoint reads: a catalog, a selector, an analysis run and a discovery epoch
	put_at("keep/catalog.json", CATALOG_A);
	put_at("reports/selector.c", "int dm_select_predictor(void) { return 0; }\n");
	put_at("reports/selector.ts", "export const selectPredictor = () => 0;\n");
	put_at("reports/selector.tree", "dmselector 1\n");
	dm_db_run(db, "INSERT INTO analysis_runs(at, json) VALUES(5, '{\"k\":1}')", "");
	dm_db_run(
		db,
		"INSERT INTO discovery(epoch, json) VALUES(3, "
		"'{\"epoch\":3,\"elapsed_s\":3600,\"gpu\":1,\"frontier\":[]}')",
		""
	);

	// uptime accumulates across calls and is read back from the db, as it is after a daemon restart
	CHECK(dm_uptime_get(db, run) == 0);
	CHECK(dm_uptime_advance(db, run, 3600.0 * 5.9) == 21240);
	CHECK(dm_uptime_advance(db, run, -5) == 21240);
	CHECK(dm_checkpoint_tick(db, run, dm_uptime_get(db, run)) == 0);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM checkpoints", "") == 0);
	CHECK(dm_uptime_advance(db, run, 3600.0 * 0.2) >= 6 * 3600);
	CHECK(dm_checkpoint_tick(db, run, dm_uptime_get(db, run)) == 1);

	cJSON* c6 = read_ck(6);
	CHECK(c6 != NULL);
	if (c6) {
		CHECK(num(c6, "hours", NULL) == 6 && num(c6, "run", NULL) == 1);
		CHECK(
			num(c6, "catalog", "programs") == 2 && num(c6, "catalog", "validation_saved_sum") == 350
		);
		CHECK(num(c6, "catalog", "validation_saved_best") == 250);
		// first checkpoint: the whole discovery elapsed time (1 GPU hour) is "since the previous"
		CHECK(
			num(c6, "validation_per_gpu_hour", "gpu_hours") == 1 &&
			num(c6, "validation_per_gpu_hour", "rate") == 350
		);
		const char* b6 = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(
			cJSON_GetObjectItemCaseSensitive(c6, "validation_per_gpu_hour"), "basis"
		));
		CHECK(b6 && strstr(b6, "over the residual search seconds") && !strstr(b6, "GPU"));
		CHECK(cJSON_IsString(cJSON_GetObjectItemCaseSensitive(c6, "report")));
		CHECK(num(c6, "analysis", "k") == 1 && num(c6, "discovery", "epoch") == 3);
		CHECK(
			cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(
				cJSON_GetObjectItemCaseSensitive(c6, "frozen"), "files"
			)) == 4
		);
		cJSON_Delete(c6);
	}
	snprintf(p, sizeof p, "%s/keep/catalog/6h/catalog.json", root);
	CHECK(exists(p));
	snprintf(p, sizeof p, "%s/keep/catalog/6h/selector.tree", root);
	CHECK(exists(p));
	// the checkpoint and the frozen files are queued under runs/<run>/checkpoints/<h>h/
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM shards WHERE kind='checkpoint' AND status='sealed' AND r2_key "
			"LIKE"
			" 'derived/v1/runs/1/checkpoints/6h/%'",
			""
		) == 5
	);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM shards WHERE "
			"r2_key='derived/v1/runs/1/checkpoints/6h/checkpoint.json'",
			""
		) == 1
	);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM spool_files WHERE path LIKE '%/out/ck-1-6h-%'", ""
		) == 5
	);

	// the same tick again writes nothing; a hand checkpoint of an existing label is refused
	CHECK(dm_checkpoint_tick(db, run, dm_uptime_get(db, run)) == 0);
	CHECK(dm_checkpoint_write(db, run, 6, 22000, &e) == DM_EREFUSE);

	// 24 h: a later epoch and a larger catalog; the rate is the delta over the GPU time since the 6
	// h one
	put_at("keep/catalog.json", CATALOG_B);
	dm_db_run(
		db,
		"INSERT INTO discovery(epoch, json) VALUES(9, "
		"'{\"epoch\":9,\"elapsed_s\":10800,\"gpu\":1,\"frontier\":[]}')",
		""
	);
	dm_uptime_advance(db, run, 3600.0 * 19);
	CHECK(dm_checkpoint_tick(db, run, dm_uptime_get(db, run)) == 1);
	cJSON* c24 = read_ck(24);
	CHECK(c24 != NULL);
	if (c24) {
		CHECK(
			num(c24, "catalog", "validation_saved_sum") == 1000 &&
			num(c24, "catalog", "programs") == 3
		);
		CHECK(num(c24, "validation_per_gpu_hour", "previous_checkpoint_hours") == 6);
		CHECK(num(c24, "validation_per_gpu_hour", "gpu_hours") == 2);
		CHECK(num(c24, "validation_per_gpu_hour", "validation_saved_delta") == 650);
		CHECK(num(c24, "validation_per_gpu_hour", "rate") == 325);
		cJSON_Delete(c24);
	}
	// the 6 h freeze keeps the catalog as it was then
	snprintf(p, sizeof p, "%s/keep/catalog/6h/catalog.json", root);
	dm_buf cb = {0};
	CHECK(
		dm_read_file(p, &cb, 1 << 20, NULL) == DM_OK && strstr((const char*) cb.p, "\"epoch\":4")
	);
	dm_buf_free(&cb);

	// the access pool's last epoch rides along; the mutation pool has none yet
	char pd[700];
	snprintf(pd, sizeof pd, "%s/keep/discovery/access", root);
	CHECK(dm_mkdir_p(pd, NULL) == DM_OK);
	snprintf(p, sizeof p, "%s/last.json", pd);
	CHECK(dm_write_file(p, "{\"epoch\":7,\"rank_corr\":0.9}", 27, NULL) == DM_OK);

	// a long outage of the clock: both missed epochs are written in one tick; no GPU time, so no
	// rate
	dm_uptime_advance(db, run, 3600.0 * 180);
	CHECK(dm_checkpoint_tick(db, run, dm_uptime_get(db, run)) == 2);
	cJSON *c72 = read_ck(72), *c168 = read_ck(168);
	CHECK(c72 != NULL && c168 != NULL);
	if (c72) {
		const cJSON* dp = cJSON_GetObjectItemCaseSensitive(c72, "discovery_pools");
		CHECK(
			cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(
				cJSON_GetObjectItemCaseSensitive(dp, "access"), "epoch"
			)) == 7
		);
		CHECK(cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(dp, "mutation")));
		CHECK(cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(
			cJSON_GetObjectItemCaseSensitive(c72, "validation_per_gpu_hour"), "rate"
		)));
		// the rate counts the residual search's seconds, not all GPU time
		const char* nb = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(
			cJSON_GetObjectItemCaseSensitive(c72, "validation_per_gpu_hour"), "basis"
		));
		CHECK(nb && strstr(nb, "no residual search time") && !strstr(nb, "GPU"));
		cJSON_Delete(c72);
	}
	if (c168) {
		CHECK(num(c168, "validation_per_gpu_hour", "previous_checkpoint_hours") == 72);
		cJSON_Delete(c168);
	}
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM checkpoints WHERE run=1", "") == 4);
	CHECK(dm_checkpoint_tick(db, run, dm_uptime_get(db, run)) == 0);

	// by hand: any label once, and a nonsense one is refused
	CHECK(dm_checkpoint_write(db, run, 2, 7300, &e) == DM_OK);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM checkpoints WHERE run=1 AND hours=2", "") == 1);
	CHECK(dm_checkpoint_write(db, run, -1, 0, &e) == DM_EINVAL);
	// a run without an analysis freezes the catalog only
	dm_db* d2 = open_fresh("ck2");
	dm_db_run(d2, "INSERT INTO runs(label, started) VALUES('default', 1)", "");
	CHECK(dm_checkpoint_write(d2, 1, 0, 0, &e) == DM_OK);
	snprintf(p, sizeof p, "%s/keep/catalog/0h/selector.c", root);
	CHECK(!exists(p));
	cJSON* c0 = read_ck(0);
	CHECK(c0 != NULL && cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(c0, "analysis")));
	CHECK(c0 != NULL && cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(c0, "discovery")));
	if (c0) cJSON_Delete(c0);
	dm_db_close(d2);
	dm_db_close(db);
}

// #endregion

// regression: the resolver sink held BEGIN IMMEDIATE across network calls between items, so the
// heartbeat and every fetch failed with "database is locked" (first live run, 2026-11-25)
static void test_emit_short_txn(void) {
	dm_db* a = open_fresh("emit1");
	dm_db* b = open_fresh("emit1");
	dm_emit_ctx c = {.db = a, .source = "s1", .flush_s = 3600};
	dm_item it;
	memset(&it, 0, sizeof it);
	for (int i = 0; i < 3; i++) {
		snprintf(it.url, sizeof it.url, "https://example.invalid/%d.wasm", i);
		CHECK(dm_emit_item(&c, &it) == DM_OK);
	}
	// between items the sink holds no transaction: another connection writes at once
	double t0 = dm_mono();
	CHECK(dm_db_begin(b) == DM_OK);
	CHECK(dm_db_commit(b) == DM_OK);
	CHECK(dm_mono() - t0 < 1.0);
	CHECK(dm_db_i64(b, -1, "SELECT count(*) FROM items WHERE source='s1'", "") == 0);
	CHECK(dm_emit_flush(&c) == DM_OK);
	CHECK(dm_db_i64(b, -1, "SELECT count(*) FROM items WHERE source='s1'", "") == 3);
	CHECK(c.added == 3 && c.n == 0);
	// a zero interval writes every item as it arrives
	c.flush_s = 0;
	snprintf(it.url, sizeof it.url, "https://example.invalid/late.wasm");
	CHECK(dm_emit_item(&c, &it) == DM_OK);
	CHECK(dm_db_i64(b, -1, "SELECT count(*) FROM items WHERE source='s1'", "") == 4);
	free(c.buf);
	dm_db_close(b);
	dm_db_close(a);
}

// a fetch backlog must not starve resolve: with one fetch slot the first tick claims the source
static void test_resolve_not_starved(void) {
	dm_error e;
	char dbp[800];
	snprintf(dbp, sizeof dbp, "%s/state/starve.db", root);
	dm_db* db = open_fresh("starve");
	dm_set_put(db, "stages", "fetch,resolve", &e);
	dm_set_put(db, "fetch_parallel", "1", &e);
	dm_db_run(
		db, "INSERT INTO sources(id, kind, tier, spec) VALUES('s1', 'url-list', 1, '{}')", ""
	);
	for (int i = 0; i < 5; i++) {
		char url[64];
		snprintf(url, sizeof url, "file:///nonexistent/%d", i);
		dm_db_run(db, "INSERT INTO items(source, url) VALUES('s0', ?)", "s", url);
	}
	dm_sched* s = dm_sched_new(dbp);
	dm_stages_register(s);
	dm_sched_tick(s, db);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM sources WHERE id='s1' AND (status<>'pending' OR"
			" lease_owner IS NOT NULL)",
			""
		) == 1
	);
	dm_sched_wait_idle(s, 20);
	dm_sched_free(s);
	dm_db_close(db);
}

// a dyn backlog must not starve profile: with one dyn slot the first tick claims the profile job
static void test_profile_not_starved(void) {
	dm_error e;
	char dbp[800];
	snprintf(dbp, sizeof dbp, "%s/state/pstarve.db", root);
	dm_db* db = open_fresh("pstarve");
	dm_set_put(db, "stages", "dyn,profile", &e);
	dm_set_put(db, "dyn_parallel", "1", &e);
	for (int i = 1; i <= 6; i++) {
		char sha[65];
		snprintf(sha, sizeof sha, "%064d", i);
		dm_db_run(
			db, "INSERT INTO binaries(id, sha256, size, family) VALUES(?, ?, 10, ?)", "lsl",
			(int64_t) i, sha, (int64_t) i
		);
	}
	for (int i = 1; i <= 5; i++) dm_job_enqueue(db, "dyn", i);
	dm_job_enqueue(db, "profile", 6);
	dm_sched* s = dm_sched_new(dbp);
	dm_stages_register(s);
	dm_sched_tick(s, db);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM jobs WHERE stage='profile' AND (status<>'pending' OR"
			" lease_owner IS NOT NULL)",
			""
		) == 1
	);
	dm_sched_wait_idle(s, 20);
	dm_sched_free(s);
	dm_db_close(db);
}

// a module dyn cannot run (no command or nullary export) ends its job discarded with the reason, no
// retry; the stage stays built.
// dyn.c's DM_ENOTSUP used to read as "not built" and stopped every dyn job until a restart
static void test_dyn_unrunnable(void) {
	dm_error e;
	char dbp[800], path[900];
	snprintf(dbp, sizeof dbp, "%s/state/unrun.db", root);
	dm_db* db = open_fresh("unrun");
	dm_set_put(db, "stages", "dyn", &e);
	const char* sha = "ab00000000000000000000000000000000000000000000000000000000000001";
	dm_db_run(db, "INSERT INTO binaries(id, sha256, size, runnable) VALUES(1, ?, 8, 1)", "s", sha);
	dm_bin_path(path, sizeof path, sha);
	char dir[900];
	snprintf(dir, sizeof dir, "%s/bin/ab", dm_spool_root());
	CHECK(dm_mkdir_p(dir, NULL) == DM_OK);
	static const uint8_t empty[8] = {0, 'a', 's', 'm', 1, 0, 0, 0};
	CHECK(dm_write_file(path, empty, sizeof empty, NULL) == DM_OK);
	dm_job_enqueue(db, "dyn", 1);
	dm_sched* s = dm_sched_new(dbp);
	dm_stages_register(s);
	dm_sched_tick(s, db);
	dm_sched_wait_idle(s, 20);
	CHECK(!dm_sched_not_built(s, "dyn"));
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM jobs WHERE stage='dyn' AND status='discarded' AND attempts=0"
			" AND error LIKE 'no run mode can start this module:%'",
			""
		) == 1
	);
	// the job's compile cache is gone with the job
	char cache[900];
	snprintf(cache, sizeof cache, "%s/wtcache/%d/1-dyn", dm_spool_root(), dm_sched_run_id(s));
	CHECK(access(cache, F_OK) != 0);
	dm_sched_free(s);
	dm_db_close(db);
}

// fetch claims the fetch_first sources' items before older items of other sources
static void test_fetch_first(void) {
	dm_error e;
	char dbp[800];
	snprintf(dbp, sizeof dbp, "%s/state/ffirst.db", root);
	dm_db* db = open_fresh("ffirst");
	dm_set_put(db, "stages", "fetch", &e);
	dm_set_put(db, "fetch_parallel", "1", &e);
	CHECK(dm_set_put(db, "fetch_first", "w1,w2", &e) == DM_OK);
	CHECK(dm_set_put(db, "fetch_first", "w1','x", &e) == DM_EINVAL);
	CHECK(dm_set_put(db, "fetch_first", "w1,,w2", &e) == DM_EINVAL);
	dm_db_run(
		db,
		"INSERT INTO items(id, source, url) VALUES(1, 'npm', 'file:///nonexistent/n1'),"
		" (2, 'npm', 'file:///nonexistent/n2'), (3, 'w2', 'file:///nonexistent/w')",
		""
	);
	dm_sched* s = dm_sched_new(dbp);
	dm_stages_register(s);
	dm_sched_tick(s, db);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM items WHERE id=3 AND (status<>'pending' OR lease_owner IS NOT "
			"NULL)",
			""
		) == 1
	);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM items WHERE id IN (1,2) AND status='pending' AND lease_owner IS "
			"NULL",
			""
		) == 2
	);
	dm_sched_wait_idle(s, 20);
	dm_sched_free(s);
	dm_db_close(db);
}

// a big fetch that meets a held net lock goes back to pending without spending an attempt
static void test_fetch_lock_held(void) {
	struct stat st;
	if (stat(dm_net_lock_path(), &st) == 0) {
		fprintf(stderr, "  skip: %s is held by another project\n", dm_net_lock_path());
		return;
	}
	if (mkdir(dm_net_lock_path(), 0700) != 0) return;
	dm_error e;
	char dbp[800];
	snprintf(dbp, sizeof dbp, "%s/state/flock.db", root);
	dm_db* db = open_fresh("flock");
	dm_set_put(db, "stages", "fetch", &e);
	dm_set_put(db, "fetch_parallel", "1", &e);
	dm_db_run(
		db,
		"INSERT INTO items(id, source, url, expect_size) VALUES(1, 'npm', "
		"'file:///nonexistent/big',"
		" 209715200)",
		""
	);
	dm_sched* s = dm_sched_new(dbp);
	dm_stages_register(s);
	dm_sched_tick(s, db);
	dm_sched_wait_idle(s, 20);
	rmdir(dm_net_lock_path());
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM items WHERE id=1 AND status='pending' AND attempts=0", ""
		) == 1
	);
	dm_sched_free(s);
	dm_db_close(db);
}

// a shard whose upload verified and whose file was reaped, with the row update lost, is recorded
static void test_upload_after_reap(void) {
	dm_error e;
	char dbp[800], gone[800];
	snprintf(dbp, sizeof dbp, "%s/state/upreap.db", root);
	snprintf(gone, sizeof gone, "%s/out/static-9-000001.ndjson.zst", spool);
	dm_db* db = open_fresh("upreap");
	dm_set_put(db, "stages", "upload", &e);
	dm_db_run(
		db,
		"INSERT INTO shards(id, kind, path, status, rows, bytes, r2_key, run, seq, created) VALUES"
		"(5, 'static', ?, 'sealed', 3, 100, 'derived/v1/runs/9/static/shard-000001.ndjson.zst', 9, "
		"1, 0)",
		"s", gone
	);
	dm_db_run(
		db,
		"INSERT INTO spool_files(path, inode, dev, size, uid, created, uploaded, r2_key, md5, "
		"reaped,"
		" owner_kind, owner_id) VALUES(?, 1, 1, 100, 0, 0, 1, "
		"'derived/v1/runs/9/static/shard-000001.ndjson.zst',"
		" '0123456789abcdef0123456789abcdef', 1, 'shard', 5)",
		"s", gone
	);
	dm_sched* s = dm_sched_new(dbp);
	dm_stages_register(s);
	for (int i = 0;
		 i < 20 &&
		 dm_db_i64(db, 0, "SELECT count(*) FROM shards WHERE id=5 AND status='uploaded'", "") == 0;
		 i++) {
		dm_sched_tick(s, db);
		dm_sched_wait_idle(s, 20);
	}
	dm_sched_free(s);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM shards WHERE id=5 AND status='uploaded' AND"
			" md5='0123456789abcdef0123456789abcdef'",
			""
		) == 1
	);
	dm_db_close(db);
}

int main(void) {
	make_root(root, sizeof root);
	snprintf(spool, sizeof spool, "%s", dm_spool_root());
	char logs[700];
	snprintf(logs, sizeof logs, "%s/logs", root);
	dm_log_init(logs);
	test_sample_gate();
	test_reservoir();
	test_reservoir_pool_cap();
	test_sample_drop();
	test_artifact_reap();
	test_snapshot_load();
	test_snapshot_restore();
	test_alloc_stage();
	test_report_synthetic();
	test_init_images();
	test_emit_short_txn();
	test_init_rows_routing();
	test_static_write_failure();
	test_quality();
	test_quality_stages();
	test_analysis_inputs_links();
	test_analysis_inputs_ladder_domains();
	test_checkpoints();
	test_discovery_record();
	test_frozen_mixed();
	test_dyn_unrunnable();
	test_resolve_not_starved();
	test_fetch_first();
	test_fetch_lock_held();
	test_profile_not_starved();
	test_upload_after_reap();
	return t_done("test_stages");
}
