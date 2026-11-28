#include "../../src/core/log.h"
#include "core_test.h"

#include <pthread.h>
#include <stdlib.h>

static void test_hash_and_hex(void) {
	char h[65], m[33];
	dm_sha256_hex("", 0, h);
	CHECK(!strcmp(h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
	dm_sha256_hex("abc", 3, h);
	CHECK(!strcmp(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
	dm_md5_hex("abc", 3, m);
	CHECK(!strcmp(m, "900150983cd24fb0d6963f7d28e17f72"));
	uint8_t raw[4] = {0xde, 0xad, 0xbe, 0xef}, back[4];
	char hx[9];
	dm_hex(raw, 4, hx);
	CHECK(!strcmp(hx, "deadbeef"));
	CHECK(dm_unhex("DEADbeef", back, 4) == 0 && !memcmp(raw, back, 4));
	CHECK(dm_unhex("zz", back, 1) == -1);
}

static void test_files_hash(const char* root) {
	char p[700], h[65], m[33];
	snprintf(p, sizeof p, "%s/tmp.txt", root);
	dm_error e;
	CHECK(dm_write_file(p, "abc", 3, &e) == DM_OK);
	int64_t size = 0;
	CHECK(dm_sha256_file(p, h, &size, &e) == DM_OK && size == 3);
	CHECK(!strcmp(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
	CHECK(dm_md5_file(p, m, &e) == DM_OK && !strcmp(m, "900150983cd24fb0d6963f7d28e17f72"));
	CHECK(dm_sha256_file("/nonexistent/zz", h, NULL, &e) == DM_EIO);
	dm_buf b = {0};
	CHECK(dm_read_file(p, &b, 0, &e) == DM_OK && b.n == 3 && !memcmp(b.p, "abc", 3));
	dm_buf c = {0};
	CHECK(dm_read_file(p, &c, 2, &e) == DM_ELIMIT);
	dm_buf_free(&b);
	dm_buf_free(&c);
	char deep[800];
	snprintf(deep, sizeof deep, "%s/a/b/c", root);
	CHECK(dm_mkdir_p(deep, &e) == DM_OK && exists(deep));
	CHECK(dm_mkdir_p(deep, &e) == DM_OK);

	// a daemon user and the operator share ROOT through a default ACL, whose mask follows the
	// creation mode, so the engine asks for group write and leaves the narrowing to the umask
	mode_t old = umask(0);
	char gd[800], gf[800];
	snprintf(gd, sizeof gd, "%s/g/h", root);
	snprintf(gf, sizeof gf, "%s/g/file.txt", root);
	struct stat st;
	CHECK(dm_mkdir_p(gd, &e) == DM_OK && stat(gd, &st) == 0 && (st.st_mode & 0777) == 0775);
	CHECK(
		dm_write_file(gf, "x", 1, &e) == DM_OK && stat(gf, &st) == 0 && (st.st_mode & 0777) == 0664
	);
	umask(022);
	CHECK(
		dm_write_file(gf, "y", 1, &e) == DM_OK && stat(gf, &st) == 0 && (st.st_mode & 0777) == 0644
	);
	umask(old);
}

// regression: the temp name was path.tmp.<pid>, shared by every worker thread, so two extract jobs
// storing the same binary truncated each other's temp and one rename failed (first live run)
typedef struct {
	const char* path;
	const uint8_t* buf;
	size_t n;
	int fails;
} wr_arg;

static void* writer(void* p) {
	wr_arg* a = p;
	for (int i = 0; i < 50; i++) {
		dm_error e = {0};
		if (dm_write_file(a->path, a->buf, a->n, &e) != DM_OK) a->fails++;
	}
	return NULL;
}

static void test_concurrent_write(const char* root) {
	char p[700];
	snprintf(p, sizeof p, "%s/same.bin", root);
	static uint8_t buf[65536];
	for (size_t i = 0; i < sizeof buf; i++) buf[i] = (uint8_t) (i * 31 + 7);
	pthread_t t[8];
	wr_arg a[8];
	for (int i = 0; i < 8; i++) {
		a[i] = (wr_arg){p, buf, sizeof buf, 0};
		pthread_create(&t[i], NULL, writer, &a[i]);
	}
	int fails = 0;
	for (int i = 0; i < 8; i++) {
		pthread_join(t[i], NULL);
		fails += a[i].fails;
	}
	CHECK(fails == 0);
	dm_buf b = {0};
	dm_error e;
	CHECK(
		dm_read_file(p, &b, 0, &e) == DM_OK && b.n == sizeof buf && !memcmp(b.p, buf, sizeof buf)
	);
	dm_buf_free(&b);
}

static void test_sizes_and_time(void) {
	CHECK(dm_parse_size("512") == 512);
	CHECK(dm_parse_size("4M") == 4194304);
	CHECK(dm_parse_size("4MiB") == 4194304);
	CHECK(dm_parse_size("60G") == 64424509440LL);
	CHECK(dm_parse_size("1.5G") == 1610612736LL);
	CHECK(dm_parse_size("2T") == 2199023255552LL);
	CHECK(dm_parse_size("7k") == 7168);
	CHECK(dm_parse_size("") == -1);
	CHECK(dm_parse_size(NULL) == -1);
	CHECK(dm_parse_size("x") == -1);
	CHECK(dm_parse_size("-1") == -1);
	CHECK(dm_parse_size("4Q") == -1);
	CHECK(dm_parse_size("4MBB") == -1);
	char s[32];
	dm_fmt_size(s, sizeof s, 512);
	CHECK(!strcmp(s, "512 B"));
	dm_fmt_size(s, sizeof s, 3ull << 30);
	CHECK(!strcmp(s, "3.0 GiB"));
	char ts[20];
	dm_utc(ts, 0);
	CHECK(!strcmp(ts, "19700101T000000Z"));
	double a = dm_mono();
	CHECK(dm_mono() >= a);
	CHECK(dm_now() > 1700000000);
}

static void test_buf_and_mem(void) {
	dm_buf b = {0};
	CHECK(dm_buf_put(&b, "ab", 2) == DM_OK && dm_buf_printf(&b, "-%d", 42) == DM_OK);
	CHECK(b.n == 5 && !strcmp((char*) b.p, "ab-42"));
	for (int i = 0; i < 10000; i++) dm_buf_put(&b, "xxxxxxxx", 8);
	CHECK(b.n == 80005 && b.p[b.n] == 0);
	dm_buf_free(&b);
	CHECK(b.p == NULL && b.n == 0);

	dm_mem m;
	CHECK(dm_mem_init(&m, 1u << 24) == DM_OK && m.npages == 4096);
	CHECK(dm_mem_page(&m, 0) == NULL);
	for (uint32_t p = 0; p < 600; p += 3) {
		uint8_t* pg = dm_mem_page_rw(&m, p);
		CHECK(pg != NULL);
		memset(pg, (int) (p & 0xff), DM_PAGE);
	}
	int ok = 1;
	for (uint32_t p = 0; p < 600; p += 3) ok &= dm_mem_page(&m, p)[DM_PAGE - 1] == (p & 0xff);
	CHECK(ok);
	CHECK(dm_mem_page(&m, 1) == NULL);
	CHECK(dm_mem_page_rw(&m, 4096) == NULL && dm_mem_page(&m, 4096) == NULL);
	CHECK(dm_mem_page_rw(&m, 3) == dm_mem_page_rw(&m, 3));
	dm_mem_free(&m);
	CHECK(m.pages == NULL);
	CHECK(dm_mem_init(&m, (uint64_t) UINT32_MAX * DM_PAGE * 2) == DM_ELIMIT);
}

static void test_run_argv(const char* root) {
	dm_error e;
	int st = -1;
	dm_buf out = {0};
	char* echo[] = {"echo", "hello", NULL};
	dm_run_opts o = {.argv = echo, .out = &out, .timeout_ms = 5000};
	CHECK(dm_run_argv(&o, &st, &e) == DM_OK && st == 0 && !strcmp((char*) out.p, "hello\n"));
	dm_buf_free(&out);

	char* lit[] = {"echo", "a; echo pwned", "$HOME", NULL};
	o.argv = lit;
	CHECK(dm_run_argv(&o, &st, &e) == DM_OK && !strcmp((char*) out.p, "a; echo pwned $HOME\n"));
	dm_buf_free(&out);

	char* three[] = {"sh", "-c", "exit 3", NULL};
	o.argv = three;
	CHECK(dm_run_argv(&o, &st, &e) == DM_OK && st == 3);

	char* both[] = {"sh", "-c", "echo out; echo err 1>&2", NULL};
	o.argv = both;
	dm_buf_free(&out);
	CHECK(
		dm_run_argv(&o, &st, &e) == DM_OK && strstr((char*) out.p, "out") &&
		strstr((char*) out.p, "err")
	);
	dm_buf_free(&out);

	char* missing[] = {"definitely-not-a-program-zz", NULL};
	o.argv = missing;
	CHECK(dm_run_argv(&o, &st, &e) == DM_ESUB);

	char* sleeper[] = {"sleep", "5", NULL};
	dm_run_opts t = {.argv = sleeper, .timeout_ms = 200};
	double t0 = dm_mono();
	CHECK(dm_run_argv(&t, &st, &e) == DM_ESUB && strstr(e.msg, "timeout") && st == 128 + 15);
	CHECK(dm_mono() - t0 < 2.0);

	char* stubborn[] = {"sh", "-c", "trap '' TERM; sleep 5", NULL};
	dm_run_opts k = {.argv = stubborn, .timeout_ms = 200, .kill_grace_ms = 200};
	t0 = dm_mono();
	CHECK(dm_run_argv(&k, &st, &e) == DM_ESUB && st == 128 + 9);
	CHECK(dm_mono() - t0 < 2.0);

	char* yes[] = {"yes", NULL};
	dm_run_opts c = {.argv = yes, .out = &out, .out_cap = 1000, .timeout_ms = 5000};
	CHECK(dm_run_argv(&c, &st, &e) == DM_ELIMIT && out.n == 1000);
	dm_buf_free(&out);

	char* cat[] = {"cat", NULL};
	dm_run_opts in = {
		.argv = cat, .stdin_data = "piped text", .stdin_len = 10, .out = &out, .timeout_ms = 5000
	};
	CHECK(dm_run_argv(&in, &st, &e) == DM_OK && !strcmp((char*) out.p, "piped text"));
	dm_buf_free(&out);

	size_t big_n = 1 << 20;
	char* big = malloc(big_n);
	memset(big, 'x', big_n);
	dm_run_opts bi = {
		.argv = cat, .stdin_data = big, .stdin_len = big_n, .out = &out, .timeout_ms = 10000
	};
	CHECK(dm_run_argv(&bi, &st, &e) == DM_OK && out.n == big_n);
	free(big);
	dm_buf_free(&out);

	char f1[700], f2[700];
	snprintf(f1, sizeof f1, "%s/in.txt", root);
	snprintf(f2, sizeof f2, "%s/out.txt", root);
	put_file(f1, "from file");
	dm_run_opts fo = {.argv = cat, .stdin_path = f1, .stdout_path = f2, .timeout_ms = 5000};
	CHECK(dm_run_argv(&fo, &st, &e) == DM_OK && st == 0);
	dm_buf r = {0};
	CHECK(dm_read_file(f2, &r, 0, &e) == DM_OK && !strcmp((char*) r.p, "from file"));
	dm_buf_free(&r);

	char* nothing[] = {NULL};
	dm_run_opts z = {.argv = nothing};
	CHECK(dm_run_argv(&z, &st, &e) == DM_EINVAL);
}

static void test_log(const char* root) {
	char dir[700];
	snprintf(dir, sizeof dir, "%s/logs", root);
	dm_log_init(dir);
	dm_log_set_level(DM_LOG_INFO);
	dm_log(DM_LOG_INFO, "first line");
	dm_log(DM_LOG_DEBUG, "not written");
	dm_buf t = {0};
	CHECK(
		dm_log_tail("engine", 5, &t) == DM_OK && strstr((char*) t.p, "INFO  first line") &&
		!strstr((char*) t.p, "not written")
	);
	CHECK(t.p[0] >= '0' && t.p[0] <= '2' && strchr((char*) t.p, 'T') && strchr((char*) t.p, 'Z'));
	dm_buf_free(&t);

	setenv("CLOUDFLARE_API_TOKEN", "tok-0123456789abcdef", 1);
	dm_log(DM_LOG_ERROR, "failed with tok-0123456789abcdef in the message");
	CHECK(
		dm_log_tail("engine", 2, &t) == DM_OK && strstr((char*) t.p, "***") &&
		!strstr((char*) t.p, "0123456789abcdef")
	);
	dm_buf_free(&t);
	unsetenv("CLOUDFLARE_API_TOKEN");

	dm_log_set_limit(300);
	for (int i = 0; i < 40; i++)
		dm_logf("rot", DM_LOG_INFO, "line number %d with some padding to fill space", i);
	char p[800];
	int ok = 1;
	for (int i = 1; i <= 3; i++) {
		snprintf(p, sizeof p, "%s/rot.log.%d", dir, i);
		ok &= exists(p);
	}
	snprintf(p, sizeof p, "%s/rot.log.4", dir);
	CHECK(ok && !exists(p));
	snprintf(p, sizeof p, "%s/rot.log", dir);
	struct stat st;
	CHECK(stat(p, &st) == 0 && st.st_size < 600);
	dm_log_set_limit(32 << 20);
	dm_logf("reap", DM_LOG_INFO, "to the reap log");
	snprintf(p, sizeof p, "%s/reap.log", dir);
	CHECK(exists(p));
	CHECK(dm_log_tail("nope", 3, &t) == DM_EIO);
}

static void test_net_lock_path(void) {
	unsetenv("DERIVED_NET_LOCK");
	CHECK(!strcmp(dm_net_lock_path(), "/tmp/derived-net.lock"));
	setenv("DERIVED_NET_LOCK", "", 1);
	CHECK(!strcmp(dm_net_lock_path(), "/tmp/derived-net.lock"));
	setenv("DERIVED_NET_LOCK", "/tmp/override-net.lock", 1);
	CHECK(!strcmp(dm_net_lock_path(), "/tmp/override-net.lock"));
	unsetenv("DERIVED_NET_LOCK");
}

int main(void) {
	char root[600];
	make_root(root, sizeof root);
	test_net_lock_path();
	test_hash_and_hex();
	test_files_hash(root);
	test_concurrent_write(root);
	test_sizes_and_time();
	test_buf_and_mem();
	test_run_argv(root);
	test_log(root);
	return t_done("test_util");
}
