// dm_fetch and dm_head_size. file:// is always run; the HTTPS cases run only with DM_NET_TESTS=1.
#include "../../src/core/io.h"
#include "../../src/core/util.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int checks, fails;
#define CHECK(c)                                                                                   \
	do {                                                                                           \
		checks++;                                                                                  \
		if (!(c)) {                                                                                \
			fails++;                                                                               \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                           \
		}                                                                                          \
	} while (0)

static char base[256];

static void make_src(const char* path, size_t n) {
	FILE* f = fopen(path, "wb");
	if (!f) abort();
	for (size_t i = 0; i < n; i++) fputc((int) (i * 7 + 3) & 255, f);
	fclose(f);
}

static void test_file(void) {
	char src[300], dst[300], url[400];
	snprintf(src, sizeof src, "%s/src.bin", base);
	snprintf(dst, sizeof dst, "%s/dst.bin", base);
	snprintf(url, sizeof url, "file://%s", src);
	make_src(src, 1000);

	dm_error e = {0};
	dm_fetch_req req = {
		.url = url,
		.dest = dst,
		.max_bytes = 1 << 20,
		.rate_bytes_s = 0,
		.timeout_s = 60,
		.take_net_lock = 0
	};
	dm_fetch_res res;
	int rc = dm_fetch(&req, &res, &e);
	CHECK(rc == DM_OK);
	CHECK(res.bytes == 1000);
	char want[65];
	int64_t sz = 0;
	dm_sha256_file(src, want, &sz, &e);
	CHECK(!strcmp(res.sha256, want) && strlen(res.sha256) == 64);

	dm_fetch_req big = req;
	big.max_bytes = 10;
	big.dest = dst;
	unlink(dst);
	CHECK(dm_fetch(&big, &res, &e) == DM_ELIMIT);

	// the net lock is taken and released on success; a lock held elsewhere is left alone
	struct stat st;
	if (stat(dm_net_lock_path(), &st) == 0) {
		fprintf(stderr, "  skip: %s is held by another project\n", dm_net_lock_path());
	}
	else {
		unlink(dst);
		req.take_net_lock = 1;
		CHECK(dm_fetch(&req, &res, &e) == DM_OK);
		CHECK(stat(dm_net_lock_path(), &st) != 0);
	}
}

// the static server ignores Range, so resuming a partial file gets 200 and curl exits 33;
// the fetch must start the file over (491 items failed for good on jsdelivr this way)
static void test_resume_ignored(void) {
	if (system("node --version >/dev/null 2>&1") != 0) {
		fprintf(stderr, "  skip: no node for the range-ignoring server\n");
		return;
	}
	char src[300], dst[300], url[400], port[16];
	snprintf(src, sizeof src, "%s/whole.bin", base);
	snprintf(dst, sizeof dst, "%s/part.bin", base);
	make_src(src, 5000);
	snprintf(port, sizeof port, "%d", 20000 + (int) (getpid() % 20000));
	pid_t pid = fork();
	if (pid == 0) {
		int fd = open("/dev/null", O_WRONLY);
		dup2(fd, 1), dup2(fd, 2);
		execlp("node", "node", "tests/fixtures/static_server.ts", port, base, (char*) NULL);
		_exit(127);
	}
	snprintf(url, sizeof url, "http://127.0.0.1:%s/whole.bin", port);
	dm_error e = {0};
	dm_fetch_req req = {.url = url, .dest = dst, .max_bytes = 1 << 20, .timeout_s = 30};
	dm_fetch_res res;
	int rc = DM_EIO;
	for (int i = 0; i < 50 && rc != DM_OK; i++) {
		usleep(100000);
		FILE* f = fopen(dst, "wb");
		if (f) fwrite("partial", 1, 7, f), fclose(f);
		rc = dm_fetch(&req, &res, &e);
		if (rc != DM_OK && strstr(e.msg, "exit 33")) break;
	}
	kill(pid, SIGTERM);
	waitpid(pid, NULL, 0);
	char want[65];
	int64_t sz = 0;
	dm_sha256_file(src, want, &sz, &e);
	CHECK(rc == DM_OK && res.bytes == 5000 && !strcmp(res.sha256, want));
}

// curl refuses a space in a URL (exit 3), so the fetch encodes it and leaves encoded URLs
// alone; an npm path "dossier sans titre" failed for good this way (2026-11-27)
static void test_space_url(void) {
	char src[300], dst[300], url[400];
	snprintf(src, sizeof src, "%s/dossier sans titre.bin", base);
	snprintf(dst, sizeof dst, "%s/space.bin", base);
	make_src(src, 300);
	dm_error e = {0};
	dm_fetch_res res;
	snprintf(url, sizeof url, "file://%s", src);
	dm_fetch_req req = {.url = url, .dest = dst, .max_bytes = 1 << 20, .timeout_s = 30};
	CHECK(dm_fetch(&req, &res, &e) == DM_OK && res.bytes == 300);
	unlink(dst);
	snprintf(url, sizeof url, "file://%s/dossier%%20sans%%20titre.bin", base);
	CHECK(dm_fetch(&req, &res, &e) == DM_OK && res.bytes == 300);
}

static void test_https(void) {
	if (!getenv("DM_NET_TESTS")) {
		fprintf(stderr, "  skip: DM_NET_TESTS not set (HTTPS cases)\n");
		return;
	}
	char dst[300];
	snprintf(dst, sizeof dst, "%s/js.json", base);
	const char* url =
		"https://data.jsdelivr.com/v1/packages/npm/esbuild-wasm@0.28.2?structure=flat";
	dm_error e = {0};
	dm_fetch_req req = {.url = url, .dest = dst, .max_bytes = 1 << 20, .timeout_s = 60};
	dm_fetch_res res;
	CHECK(dm_fetch(&req, &res, &e) == DM_OK);
	CHECK(res.http_status == 200 && res.bytes > 500);
	int64_t sz = -2;
	CHECK(dm_head_size(url, &sz, &e) == DM_OK && sz > 0);

	dm_fetch_req nf = {
		.url = "https://data.jsdelivr.com/v1/packages/npm/no-such-pkg-io-test",
		.dest = dst,
		.max_bytes = 1 << 20,
		.timeout_s = 60
	};
	unlink(dst);
	CHECK(dm_fetch(&nf, &res, &e) == DM_ESUB && res.http_status == 404);
}

int main(void) {
	snprintf(base, sizeof base, "/tmp/io-fetch-XXXXXX");
	if (!mkdtemp(base)) return 1;
	test_file();
	test_space_url();
	test_resume_ignored();
	test_https();
	printf("test_fetch: %d checks, %d failed\n", checks, fails);
	return fails ? 1 : 0;
}
