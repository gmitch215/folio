#include "../../src/core/db.h"
#include "../../src/core/log.h"
#include "core_test.h"

#include <errno.h>

static char root[600], spool[700];
static dm_db* db;
static int n_files;

static void set_mode(const char* m) {
	dm_error e;
	if (dm_set_put(db, "reap_mode", m, &e)) {
		fprintf(stderr, "%s\n", e.msg);
		exit(2);
	}
}

// a registered spool file with the given upload state
static void make(char* path, const char* name, int uploaded) {
	dm_error e;
	snprintf(path, 700, "%s/bin/%s", spool, name);
	put_file(path, "payload bytes");
	n_files++;
	CHECK(dm_spool_register(db, path, "binary", n_files, &e) == DM_OK);
	if (uploaded)
		CHECK(
			dm_spool_mark_uploaded(db, path, "derived/v1/bin/pack-000001.zst", "abcdef", &e) ==
			DM_OK
		);
}

static void refused(const char* path, const char* why_part) {
	dm_error e = {0};
	int rc = dm_safe_unlink(db, path, &e);
	CHECK(rc == DM_EREFUSE);
	if (why_part) CHECK(strstr(e.msg, why_part) != NULL);
	if (rc != DM_EREFUSE || (why_part && !strstr(e.msg, why_part)))
		fprintf(stderr, "  got: %d %s\n", rc, e.msg);
}

static void test_root_init(void) {
	dm_error e;
	CHECK(dm_root_init("/", &e) == DM_EREFUSE);
	CHECK(dm_root_init("/nonexistent/zz", &e) == DM_EREFUSE);
	CHECK(dm_root_init(NULL, &e) == DM_EREFUSE);
	make_root(root, sizeof root);
	snprintf(spool, sizeof spool, "%s", dm_spool_root());
	CHECK(!strcmp(spool + strlen(root), "/spool"));
	char p[800];
	snprintf(p, sizeof p, "%s/keep/rows", root);
	CHECK(exists(p));
	snprintf(p, sizeof p, "%s/bin", spool);
	CHECK(exists(p));
	CHECK(dm_path(p, sizeof p, "logs/x.log") == DM_OK && !strcmp(p + strlen(root), "/logs/x.log"));
	char tiny[8];
	CHECK(dm_path(tiny, sizeof tiny, "state/engine.db") == DM_EINVAL);
}

static void test_path_inside(void) {
	char p[900], link[900];
	CHECK(dm_path_inside(root, root));
	snprintf(p, sizeof p, "%s/spool/new-file", root);
	CHECK(dm_path_inside(root, p));
	snprintf(p, sizeof p, "%s/spool/../keep/x", root);
	CHECK(!dm_path_inside(root, p));
	CHECK(!dm_path_inside(root, "/tmp/x"));
	CHECK(!dm_path_inside(root, "relative"));
	CHECK(!dm_path_inside("/nonexistent", p));
	snprintf(p, sizeof p, "%s/spool/escape", root);
	CHECK(symlink("/tmp", p) == 0);
	snprintf(link, sizeof link, "%s/spool/escape/x", root);
	CHECK(!dm_path_inside(root, link));
	char sib[900];
	snprintf(sib, sizeof sib, "%s-sibling/x", root);
	CHECK(!dm_path_inside(root, sib));
}

static void test_refusals(void) {
	char path[700], p2[700];
	set_mode("on");
	const char* home = getenv("HOME");
	char home_x[800];
	snprintf(home_x, sizeof home_x, "%s/x", home);
	refused(home_x, "protected");
	refused(home, "protected");
	refused("/", "protected");
	refused("relative/file", "absolute");
	char up[900];
	snprintf(up, sizeof up, "%s/../x", root);
	refused(up, "..");
	snprintf(up, sizeof up, "%s/bin/../../x", spool);
	refused(up, "..");
	snprintf(up, sizeof up, "%s/bin/a*", spool);
	refused(up, "glob");
	snprintf(up, sizeof up, "%s/bin/{a,b}", spool);
	refused(up, "glob");
	refused("/tmp/some-file", "outside the spool");
	snprintf(up, sizeof up, "%s/keep/rows/x", root);
	put_file(up, "keep me");
	refused(up, "outside the spool");
	CHECK(exists(up));

	// a symlink in the spool that points at a file outside it
	char target[800];
	snprintf(target, sizeof target, "%s/keep/precious", root);
	put_file(target, "precious");
	snprintf(path, sizeof path, "%s/bin/link", spool);
	CHECK(symlink(target, path) == 0);
	dm_error e;
	CHECK(dm_spool_register(db, path, "binary", 1, &e) == DM_EREFUSE);
	dm_db_run(
		db,
		"INSERT INTO spool_files(path, inode, dev, size, uploaded, r2_key, md5) "
		"VALUES(?,0,0,0,1,'k','m')",
		"s", path
	);
	refused(path, "not a regular file");
	CHECK(exists(target));

	// a directory
	snprintf(path, sizeof path, "%s/bin/adir", spool);
	CHECK(mkdir(path, 0755) == 0);
	refused(path, "not a regular file");
	CHECK(exists(path));

	// not in the registry
	snprintf(path, sizeof path, "%s/bin/unregistered", spool);
	put_file(path, "x");
	refused(path, "not in the spool registry");
	CHECK(exists(path));

	// a file that is registered but not verified
	make(path, "unverified", 0);
	refused(path, "upload not verified");
	CHECK(exists(path));

	// inode changed: another file renamed over the registered one
	make(path, "swapped", 1);
	snprintf(p2, sizeof p2, "%s/bin/swapped-new", spool);
	put_file(p2, "different file");
	CHECK(rename(p2, path) == 0);
	refused(path, "inode differs");
	CHECK(exists(path));

	// size changed after registration
	make(path, "grown", 1);
	FILE* f = fopen(path, "a");
	fputs("more", f);
	fclose(f);
	refused(path, "size differs");
	CHECK(exists(path));

	// another device than the spool
	make(path, "otherdev", 1);
	dm_test_dev_skew = 1;
	refused(path, "another device");
	dm_test_dev_skew = 0;
	CHECK(exists(path));
	struct stat a, b;
	if (stat("/tmp", &a) == 0 && stat(spool, &b) == 0 && a.st_dev != b.st_dev) {
		char tmpf[] = "/tmp/core-dev-XXXXXX";
		int fd = mkstemp(tmpf);
		close(fd);
		refused(tmpf, "outside the spool");
		CHECK(exists(tmpf));
		printf(
			"note: /tmp is on another device than ROOT; real cross-device file refused (outside "
			"spool)\n"
		);
	}
	else
		printf(
			"note: /tmp shares a device with ROOT; the device rule is covered by dm_test_dev_skew "
			"only\n"
		);

	// registry already says reaped
	make(path, "reaped", 1);
	dm_db_run(db, "UPDATE spool_files SET reaped=1 WHERE path=?", "s", path);
	refused(path, "already reaped");
	CHECK(exists(path));

	// uploaded flag without a key
	make(path, "nokey", 1);
	dm_db_run(db, "UPDATE spool_files SET r2_key=NULL WHERE path=?", "s", path);
	refused(path, "no verified R2 object");

	// reap_mode off
	make(path, "modeoff", 1);
	set_mode("off");
	refused(path, "reap_mode is off");
	CHECK(exists(path));

	// reap_mode dry: checks run, nothing changes
	set_mode("dry");
	dm_error de;
	CHECK(dm_safe_unlink(db, path, &de) == 1);
	CHECK(
		exists(path) &&
		dm_db_i64(db, 0, "SELECT reaped FROM spool_files WHERE path=?", "s", path) == 0
	);
	set_mode("on");
}

static void test_unlink_success(void) {
	char path[700];
	dm_error e;
	set_mode("on");
	make(path, "ok-file", 1);
	CHECK(dm_safe_unlink(db, path, &e) == 0);
	CHECK(!exists(path));
	CHECK(dm_db_i64(db, 0, "SELECT reaped FROM spool_files WHERE path=?", "s", path) == 1);
	refused(path, NULL);

	// a path with a dot-dot free but redundant slash form resolves to the same file
	make(path, "ok-file2", 1);
	char odd[800];
	snprintf(odd, sizeof odd, "%s//bin///ok-file2", spool);
	CHECK(dm_safe_unlink(db, odd, &e) == 0 && !exists(path));

	CHECK(dm_spool_mark_uploaded(db, "/tmp/unregistered", "k", "m", &e) == DM_EREFUSE);
	snprintf(odd, sizeof odd, "%s/bin/never-registered", spool);
	put_file(odd, "x");
	CHECK(dm_spool_mark_uploaded(db, odd, "k", "m", &e) == DM_EINVAL);
	CHECK(dm_spool_size(db) > 0);

	char dir[800];
	snprintf(dir, sizeof dir, "%s/bin/dirX", spool);
	mkdir(dir, 0755);
	CHECK(dm_spool_register(db, dir, "binary", 1, &e) == DM_EREFUSE);
	CHECK(dm_spool_register(db, "/tmp/x", "binary", 1, &e) == DM_EREFUSE);
}

static void test_reap_pass(void) {
	char a[700], b[700], c[700], d[700];
	dm_reap_stats st;
	dm_error e;
	set_mode("dry");
	make(a, "p-a", 1);
	make(b, "p-b", 1);
	make(c, "p-c", 1);
	make(d, "p-d", 0);
	put_file(c, "tampered content that changes the size");
	CHECK(dm_reap_pass(db, 0, &st, &e) == DM_OK);
	CHECK(st.would >= 2 && st.unlinked == 0 && exists(a) && exists(b) && exists(c));
	CHECK(exists(st.plan) && strstr(st.plan, "reap-plan-") && strstr(st.plan, ".tsv"));
	char plan[8192];
	FILE* f = fopen(st.plan, "r");
	size_t n = fread(plan, 1, sizeof plan - 1, f);
	fclose(f);
	plan[n] = 0;
	CHECK(
		strstr(plan, "p-a") && strstr(plan, "p-b") && strstr(plan, "\tunlink") &&
		strstr(plan, "size differs")
	);
	CHECK(!strstr(plan, "p-d"));
	CHECK(strstr(plan, "# directories tried when empty: ") && !strstr(plan, "rmdir when empty"));
	CHECK(strstr(st.plan, "reap-plan-latest.tsv"));
	char first[sizeof st.plan];
	snprintf(first, sizeof first, "%s", st.plan);
	CHECK(dm_reap_pass(db, 0, &st, &e) == DM_OK && !strcmp(first, st.plan));

	set_mode("on");
	CHECK(dm_reap_pass(db, 1, &st, &e) == DM_OK && st.unlinked == 0 && exists(a));
	CHECK(exists(st.plan) && !strstr(st.plan, "latest"));
	CHECK(dm_reap_pass(db, 0, &st, &e) == DM_OK);
	CHECK(
		st.unlinked >= 2 && !exists(a) && !exists(b) && exists(c) && exists(d) && st.refused >= 1
	);
	CHECK(st.bytes > 0);
	set_mode("off");
	CHECK(dm_reap_pass(db, 0, &st, &e) == DM_OK && st.unlinked == 0 && exists(c));

	char logp[800];
	snprintf(logp, sizeof logp, "%s/logs/reap.log", root);
	dm_buf lg = {0};
	CHECK(
		dm_read_file(logp, &lg, 0, &e) == DM_OK && strstr((char*) lg.p, "unlinked") &&
		strstr((char*) lg.p, "refuse")
	);
	dm_buf_free(&lg);
}

// registered, empty, engine-made directories are the only ones rmdir touches
// a path reap keeps refusing goes to the back of the queue, so it cannot block the others
static void test_reap_no_starvation(void) {
	char bad[700], good[700];
	dm_reap_stats st;
	dm_error e;
	set_mode("on");
	make(bad, "a-starve-bad", 1);
	make(good, "b-starve-good", 1);
	put_file(bad, "size changed after registration");
	dm_reap_internal_batch(1);
	CHECK(dm_reap_pass(db, 0, &st, &e) == DM_OK && st.refused == 1 && exists(good));
	CHECK(dm_db_i64(db, 0, "SELECT refused FROM spool_files WHERE path=?", "s", bad) == 1);
	CHECK(
		dm_reap_pass(db, 0, &st, &e) == DM_OK && st.unlinked == 1 && !exists(good) && exists(bad)
	);
	dm_reap_internal_batch(0);
}

static void test_rmdir(void) {
	dm_error e;
	char top[800], sub[900], other[800], full[800], sl[800], shallow[800], file[950];
	snprintf(top, sizeof top, "%s/tmp/x1-aaaaaa", spool);
	snprintf(sub, sizeof sub, "%s/sub", top);
	snprintf(other, sizeof other, "%s/tmp/unregistered", spool);
	snprintf(full, sizeof full, "%s/tmp/x2-bbbbbb", spool);
	snprintf(sl, sizeof sl, "%s/tmp/linkdir", spool);
	snprintf(shallow, sizeof shallow, "%s/tmp", spool);
	snprintf(file, sizeof file, "%s/f.bin", full);
	CHECK(
		mkdir(top, 0755) == 0 && mkdir(sub, 0755) == 0 && mkdir(other, 0755) == 0 &&
		mkdir(full, 0755) == 0
	);
	put_file(file, "kept");
	CHECK(symlink("/tmp", sl) == 0);

	CHECK(dm_spool_register_dir(db, top, "item", 1, &e) == DM_OK);
	CHECK(dm_spool_register_dir(db, sub, "item", 1, &e) == DM_OK);
	CHECK(dm_spool_register_dir(db, full, "item", 2, &e) == DM_OK);
	CHECK(dm_spool_register_dir(db, sub, "item", 1, &e) == DM_OK);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM spool_dirs", "") == 3);
	CHECK(
		dm_spool_register_dir(db, shallow, "item", 1, &e) == DM_EREFUSE &&
		strstr(e.msg, "too close")
	);
	CHECK(dm_spool_register_dir(db, spool, "item", 1, &e) == DM_EREFUSE);
	CHECK(dm_spool_register_dir(db, "/tmp", "item", 1, &e) == DM_EREFUSE);
	CHECK(
		dm_spool_register_dir(db, sl, "item", 1, &e) == DM_EREFUSE &&
		strstr(e.msg, "not a directory")
	);
	CHECK(dm_spool_register_dir(db, file, "item", 1, &e) == DM_EREFUSE);

	set_mode("off");
	CHECK(
		dm_safe_rmdir(db, sub, &e) == DM_EREFUSE && strstr(e.msg, "reap_mode is off") && exists(sub)
	);
	set_mode("dry");
	CHECK(dm_safe_rmdir(db, sub, &e) == 1 && exists(sub));
	CHECK(dm_safe_rmdir(db, top, &e) == 2 && strstr(e.msg, "not empty") && exists(top));
	set_mode("on");
	CHECK(
		dm_safe_rmdir(db, other, &e) == DM_EREFUSE && strstr(e.msg, "directory registry") &&
		exists(other)
	);
	CHECK(dm_safe_rmdir(db, full, &e) == 2 && exists(full));
	CHECK(dm_safe_rmdir(db, sl, &e) == DM_EREFUSE && exists(sl));
	CHECK(dm_safe_rmdir(db, shallow, &e) == DM_EREFUSE && exists(shallow));
	CHECK(dm_safe_rmdir(db, "relative/dir", &e) == DM_EREFUSE);
	char dots[900];
	snprintf(dots, sizeof dots, "%s/../x1-aaaaaa", sub);
	CHECK(dm_safe_rmdir(db, dots, &e) == DM_EREFUSE && exists(top));

	// one pass removes the child, then the parent that became empty; the others stay
	dm_reap_stats st;
	CHECK(dm_reap_pass(db, 0, &st, &e) == DM_OK);
	CHECK(st.dirs_removed == 2 && !exists(sub) && !exists(top));
	CHECK(exists(other) && exists(full) && exists(file) && st.dirs_kept >= 1);
	CHECK(dm_db_i64(db, 0, "SELECT count(*) FROM spool_dirs WHERE removed=1", "") == 2);
	CHECK(dm_safe_rmdir(db, top, &e) == DM_EREFUSE);
	set_mode("off");
}

// the unlink acts through a descriptor on the parent, so swapping the parent for a symlink between
// the checks and the unlink cannot reach another directory
static char sw_dir[900], sw_away[900], sw_decoy[900];
static int sw_stage;

static void swap_hook(int stage, const char* canon) {
	(void) canon;
	if (stage != sw_stage) return;
	CHECK(rename(sw_dir, sw_away) == 0);
	CHECK(symlink(sw_decoy, sw_dir) == 0);
}

static void swap_setup(const char* tag, const char* leaf, int stage) {
	snprintf(sw_dir, sizeof sw_dir, "%s/bin/%s-dir", spool, tag);
	snprintf(sw_away, sizeof sw_away, "%s/bin/%s-away", spool, tag);
	snprintf(sw_decoy, sizeof sw_decoy, "%s/bin/%s-decoy", spool, tag);
	char f[1000];
	CHECK(mkdir(sw_dir, 0755) == 0 && mkdir(sw_decoy, 0755) == 0);
	snprintf(f, sizeof f, "%s/%s", sw_decoy, leaf);
	put_file(f, "decoy payload");
	sw_stage = stage;
	dm_test_unlink_hook = swap_hook;
}

static void test_unlink_race(void) {
	dm_error e;
	char f[1000], g[1000];
	set_mode("on");

	// parent swapped after the checks, before it is opened: refused, nothing unlinked anywhere
	swap_setup("r1", "victim", 1);
	snprintf(f, sizeof f, "%s/victim", sw_dir);
	put_file(f, "payload bytes");
	CHECK(dm_spool_register(db, f, "binary", 901, &e) == DM_OK);
	CHECK(dm_spool_mark_uploaded(db, f, "derived/v1/bin/pack-000001.zst", "abcdef", &e) == DM_OK);
	CHECK(dm_safe_unlink(db, f, &e) == DM_EREFUSE && strstr(e.msg, "not a plain directory"));
	snprintf(g, sizeof g, "%s/victim", sw_away);
	CHECK(exists(g));
	snprintf(g, sizeof g, "%s/victim", sw_decoy);
	CHECK(exists(g));
	CHECK(dm_db_i64(db, 0, "SELECT reaped FROM spool_files WHERE path=?", "s", f) == 0);
	dm_test_unlink_hook = NULL;

	// parent swapped after it is open: the unlink lands in the original directory, the decoy
	// survives
	swap_setup("r2", "victim", 2);
	snprintf(f, sizeof f, "%s/victim", sw_dir);
	put_file(f, "payload bytes");
	CHECK(dm_spool_register(db, f, "binary", 902, &e) == DM_OK);
	CHECK(dm_spool_mark_uploaded(db, f, "derived/v1/bin/pack-000001.zst", "abcdef", &e) == DM_OK);
	CHECK(dm_safe_unlink(db, f, &e) == 0);
	snprintf(g, sizeof g, "%s/victim", sw_away);
	CHECK(!exists(g));
	snprintf(g, sizeof g, "%s/victim", sw_decoy);
	CHECK(exists(g));
	CHECK(dm_db_i64(db, 0, "SELECT reaped FROM spool_files WHERE path=?", "s", f) == 1);
	dm_test_unlink_hook = NULL;

	// the file itself replaced by a symlink after the checks: unlinkat removes the link, never its
	// target
	char tgt[900], lk[900];
	snprintf(lk, sizeof lk, "%s/bin/r3-file", spool);
	snprintf(tgt, sizeof tgt, "%s/bin/r3-target", spool);
	put_file(tgt, "target payload");
	put_file(lk, "payload bytes");
	CHECK(dm_spool_register(db, lk, "binary", 903, &e) == DM_OK);
	CHECK(dm_spool_mark_uploaded(db, lk, "derived/v1/bin/pack-000001.zst", "abcdef", &e) == DM_OK);
	char moved[900];
	snprintf(moved, sizeof moved, "%s/bin/r3-moved", spool);
	CHECK(rename(lk, moved) == 0 && symlink(tgt, lk) == 0);
	CHECK(dm_safe_unlink(db, lk, &e) == DM_EREFUSE && exists(tgt) && exists(moved));

	// rmdir: the directory swapped for a symlink to an empty decoy before the unlink
	char par[900], rd[900];
	snprintf(par, sizeof par, "%s/bin/r4-par", spool);
	snprintf(rd, sizeof rd, "%s/leaf", par);
	CHECK(mkdir(par, 0755) == 0 && mkdir(rd, 0755) == 0);
	CHECK(dm_spool_register_dir(db, rd, "item", 904, &e) == DM_OK);
	snprintf(sw_dir, sizeof sw_dir, "%s", rd);
	snprintf(sw_away, sizeof sw_away, "%s/bin/r4-away", spool);
	snprintf(sw_decoy, sizeof sw_decoy, "%s/bin/r4-decoy", spool);
	CHECK(mkdir(sw_decoy, 0755) == 0);
	sw_stage = 2;
	dm_test_unlink_hook = swap_hook;
	CHECK(dm_safe_rmdir(db, rd, &e) != 0 && exists(sw_decoy) && exists(sw_away));
	dm_test_unlink_hook = NULL;

	// rmdir: the parent swapped before it is opened
	snprintf(par, sizeof par, "%s/bin/r5-par", spool);
	snprintf(rd, sizeof rd, "%s/leaf", par);
	CHECK(mkdir(par, 0755) == 0 && mkdir(rd, 0755) == 0);
	CHECK(dm_spool_register_dir(db, rd, "item", 905, &e) == DM_OK);
	snprintf(sw_dir, sizeof sw_dir, "%s", par);
	snprintf(sw_away, sizeof sw_away, "%s/bin/r5-away", spool);
	snprintf(sw_decoy, sizeof sw_decoy, "%s/bin/r5-decoy", spool);
	CHECK(mkdir(sw_decoy, 0755) == 0);
	snprintf(g, sizeof g, "%s/leaf", sw_decoy);
	CHECK(mkdir(g, 0755) == 0);
	sw_stage = 1;
	dm_test_unlink_hook = swap_hook;
	CHECK(dm_safe_rmdir(db, rd, &e) == DM_EREFUSE && exists(g));
	snprintf(g, sizeof g, "%s/leaf", sw_away);
	CHECK(exists(g));
	dm_test_unlink_hook = NULL;
	set_mode("off");
}

int main(void) {
	test_root_init();
	dm_log_init(NULL);
	char dir[700];
	snprintf(dir, sizeof dir, "%s/logs", root);
	dm_log_init(dir);
	dm_error e;
	char dbp[700];
	snprintf(dbp, sizeof dbp, "%s/state/engine.db", root);
	if (dm_db_open(dbp, &db, &e)) {
		fprintf(stderr, "%s\n", e.msg);
		return 2;
	}
	test_path_inside();
	test_refusals();
	test_unlink_success();
	test_reap_pass();
	test_reap_no_starvation();
	test_rmdir();
	test_unlink_race();
	dm_db_close(db);
	return t_done("test_safeio");
}
