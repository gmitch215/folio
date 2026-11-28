// R2 client. Offline: init, credential refusals and key checks. The live probe runs only with
// DM_R2_PROBE=1 and writes two objects under derived/v1/_probe/ (a pack and its index). The account
// id, endpoint and credentials are never printed.
#include "../../src/core/io.h"
#include "../../src/core/util.h"
#include "../../vendor/zstd/lib/zstd.h"

#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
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

static const char* const r2_vars[] = {
	"CLOUDFLARE_ACCOUNT_ID", "CLOUDFLARE_R2_KEY_ID", "CLOUDFLARE_R2_SECRET_ACCESS_KEY"
};

// the live probe after this test must see the real values, not the fakes set here
static void env_save(char* saved[3]) {
	for (int i = 0; i < 3; i++) {
		const char* v = getenv(r2_vars[i]);
		saved[i] = v ? strdup(v) : NULL;
	}
}

static void env_restore(char* saved[3]) {
	for (int i = 0; i < 3; i++) {
		if (saved[i])
			setenv(r2_vars[i], saved[i], 1);
		else
			unsetenv(r2_vars[i]);
		free(saved[i]);
	}
}

static void test_offline(void) {
	dm_r2 r;
	dm_error e = {0};
	char* saved[3];
	env_save(saved);
	unsetenv("CLOUDFLARE_ACCOUNT_ID");
	CHECK(dm_r2_init(&r, &e) == DM_EREFUSE);
	CHECK(strstr(e.msg, "CLOUDFLARE_ACCOUNT_ID") != NULL);

	// keys are checked before any request is made
	setenv("CLOUDFLARE_ACCOUNT_ID", "io-test-account", 1);
	setenv("CLOUDFLARE_R2_KEY_ID", "k", 1);
	setenv("CLOUDFLARE_R2_SECRET_ACCESS_KEY", "s", 1);
	CHECK(dm_r2_init(&r, &e) == DM_OK);
	CHECK(!strcmp(r.bucket, "folio") && !strcmp(r.prefix, "derived/v1/"));
	int64_t size = 0;
	char etag[65];
	CHECK(dm_r2_head(&r, "../escape", &size, etag, &e) == DM_EINVAL);
	CHECK(dm_r2_head(&r, "/abs", &size, etag, &e) == DM_EINVAL);
	dm_buf out = {0};
	CHECK(dm_r2_get_range(&r, "bad key", 0, 4, &out, &e) == DM_EINVAL);
	// a key outside the prefix is refused: the prefix is part of every key, never added again
	CHECK(dm_r2_get_range(&r, "runs/1/rows/shard-000001.tsv.zst", 0, 4, &out, &e) == DM_EINVAL);
	dm_buf_free(&out);
	env_restore(saved);
}

// a server for one fake_s3.ts mode; returns its pid, or 0 when node is missing
static pid_t fake_s3(const char* dir, const char* mode, int port) {
	char ready[600], ps[16];
	snprintf(ready, sizeof ready, "%s/ready", dir);
	snprintf(ps, sizeof ps, "%d", port);
	pid_t pid = fork();
	if (pid == 0) {
		int fd = open("/dev/null", O_WRONLY);
		dup2(fd, 1), dup2(fd, 2);
		execlp("node", "node", "tests/fixtures/fake_s3.ts", ps, dir, mode, (char*) NULL);
		_exit(127);
	}
	for (int i = 0; i < 100 && access(ready, F_OK); i++) usleep(50000);
	if (access(ready, F_OK)) {
		kill(pid, SIGTERM);
		waitpid(pid, NULL, 0);
		return 0;
	}
	return pid;
}

static int file_has(const char* path, const char* needle, int* count) {
	dm_buf b = {0};
	if (dm_read_file(path, &b, 1 << 20, NULL)) return 0;
	dm_buf_put(&b, "", 1);
	int n = 0;
	for (const char* p = (char*) b.p; (p = strstr(p, needle)); p++) n++;
	dm_buf_free(&b);
	if (count) *count = n;
	return n > 0;
}

// multipart against a local fake: part 2 answers 500 once and is retried alone, the object equals
// the file and carries its md5; a complete answered 200 with <Error> aborts the upload; files under
// multipart_min still go up in one PUT
static void test_multipart(void) {
	if (system("node --version >/dev/null 2>&1") != 0) {
		fprintf(stderr, "  skip: no node for the fake S3 server\n");
		return;
	}
	char* saved[3];
	env_save(saved);
	setenv("CLOUDFLARE_R2_KEY_ID", "k", 1);
	setenv("CLOUDFLARE_R2_SECRET_ACCESS_KEY", "s", 1);
	char base[64], file[128], small[128], d1[128], d2[128], md5[33], want[33], path[300];
	snprintf(base, sizeof base, "/tmp/io-mp-XXXXXX");
	if (!mkdtemp(base)) abort();
	snprintf(file, sizeof file, "%s/shard.zst", base);
	snprintf(small, sizeof small, "%s/small.zst", base);
	snprintf(d1, sizeof d1, "%s/s1", base);
	snprintf(d2, sizeof d2, "%s/s2", base);
	mkdir(d1, 0700), mkdir(d2, 0700);
	uint8_t* data = malloc(300000);
	for (size_t i = 0; i < 300000; i++) data[i] = (uint8_t) (i * 31 + (i >> 9));
	CHECK(dm_write_file(file, data, 300000, NULL) == DM_OK);
	CHECK(dm_write_file(small, data, 50000, NULL) == DM_OK);
	int port = 30000 + (int) (getpid() % 15000);
	dm_r2 r = {.multipart_min = 100000, .part_bytes = 65536};
	snprintf(r.bucket, sizeof r.bucket, "b");
	snprintf(r.prefix, sizeof r.prefix, "derived/v1/");
	dm_error e = {0};

	pid_t pid = fake_s3(d1, "fail_once:2", port);
	if (pid) {
		snprintf(r.endpoint, sizeof r.endpoint, "http://127.0.0.1:%d", port);
		int rc = dm_r2_put_verified(&r, "derived/v1/t/shard.zst", file, "kind=test\n", md5, &e);
		if (rc) fprintf(stderr, "  multipart error: %s\n", e.msg);
		CHECK(rc == DM_OK);
		CHECK(dm_md5_file(file, want, NULL) == DM_OK && !strcmp(md5, want));
		dm_buf obj = {0};
		snprintf(path, sizeof path, "%s/object.bin", d1);
		CHECK(
			dm_read_file(path, &obj, 1 << 20, NULL) == DM_OK && obj.n == 300000 &&
			!memcmp(obj.p, data, 300000)
		);
		dm_buf_free(&obj);
		int n2 = 0, n5 = 0, n6 = 0;
		snprintf(path, sizeof path, "%s/requests.log", d1);
		CHECK(file_has(path, "partNumber=2&", &n2) && n2 == 2);
		CHECK(file_has(path, "partNumber=5&", &n5) && n5 == 1);
		CHECK(!file_has(path, "partNumber=6&", &n6));
		CHECK(file_has(path, "uploadId=u%2B1%2Fx", NULL) && !file_has(path, "DELETE", NULL));
		snprintf(path, sizeof path, "%s/meta.txt", d1);
		char m[80];
		snprintf(m, sizeof m, "x-amz-meta-content-md5=%s", want);
		CHECK(file_has(path, m, NULL) && file_has(path, "x-amz-meta-kind=test", NULL));
		CHECK(dm_r2_put_verified(&r, "derived/v1/t/small.zst", small, "", md5, &e) == DM_OK);
		snprintf(path, sizeof path, "%s/requests.log", d1);
		CHECK(file_has(path, "PUT /b/derived/v1/t/small.zst\n", NULL));
		kill(pid, SIGTERM);
		waitpid(pid, NULL, 0);
	}
	else
		CHECK(!"fake S3 server did not start");

	// part 3 outlasts one attempt's retries: the upload stays open with parts 1 and 2 in the
	// sidecar, and the next attempt reuses the upload id and sends only parts 3 to 5
	char d3[128], side[200];
	snprintf(d3, sizeof d3, "%s/s3", base);
	mkdir(d3, 0700);
	snprintf(side, sizeof side, "%s.mp", file);
	pid = fake_s3(d3, "fail_times:3:4", port + 2);
	if (pid) {
		snprintf(r.endpoint, sizeof r.endpoint, "http://127.0.0.1:%d", port + 2);
		CHECK(dm_r2_put_verified(&r, "derived/v1/t/shard.zst", file, "", md5, &e) == DM_ESUB);
		struct stat sst;
		CHECK(stat(side, &sst) == 0);
		CHECK(dm_r2_put_verified(&r, "derived/v1/t/shard.zst", file, "", md5, &e) == DM_OK);
		CHECK(stat(side, &sst) != 0);
		int n1 = 0, n3 = 0, nc = 0;
		snprintf(path, sizeof path, "%s/requests.log", d3);
		CHECK(file_has(path, "partNumber=1&", &n1) && n1 == 1);
		CHECK(file_has(path, "partNumber=3&", &n3) && n3 == 5);
		CHECK(file_has(path, "?uploads", &nc) && nc == 1);
		CHECK(!file_has(path, "DELETE", NULL));
		dm_buf obj = {0};
		snprintf(path, sizeof path, "%s/object.bin", d3);
		CHECK(
			dm_read_file(path, &obj, 1 << 20, NULL) == DM_OK && obj.n == 300000 &&
			!memcmp(obj.p, data, 300000)
		);
		dm_buf_free(&obj);
		// a sidecar whose upload id the store no longer knows starts over once
		const char* stale = "derived/v1/t/shard.zst\nstale-id\n1 abc\n";
		CHECK(dm_write_file(side, stale, strlen(stale), NULL) == DM_OK);
		CHECK(dm_r2_put_verified(&r, "derived/v1/t/shard.zst", file, "", md5, &e) == DM_OK);
		CHECK(stat(side, &sst) != 0);
		kill(pid, SIGTERM);
		waitpid(pid, NULL, 0);
	}
	else
		CHECK(!"fake S3 server did not start");

	// ranged GETs retry: two failures then the range; three failures give up
	char d4[128], d5[128];
	snprintf(d4, sizeof d4, "%s/s4", base);
	snprintf(d5, sizeof d5, "%s/s5", base);
	mkdir(d4, 0700), mkdir(d5, 0700);
	for (int k = 2; k <= 3; k++) {
		pid = fake_s3(k == 2 ? d4 : d5, k == 2 ? "get_fail:2" : "get_fail:3", port + 1 + k);
		if (!pid) {
			CHECK(!"fake S3 server did not start");
			continue;
		}
		snprintf(r.endpoint, sizeof r.endpoint, "http://127.0.0.1:%d", port + 1 + k);
		r.retry_s = 0;
		CHECK(dm_r2_put_verified(&r, "derived/v1/t/small.zst", small, "", md5, &e) == DM_OK);
		dm_buf got = {0};
		int rc = dm_r2_get_range(&r, "derived/v1/t/small.zst", 100, 4000, &got, &e);
		int ng = 0;
		snprintf(path, sizeof path, "%s/requests.log", k == 2 ? d4 : d5);
		if (k == 2) {
			CHECK(rc == DM_OK && got.n == 4000 && !memcmp(got.p, data + 100, 4000));
		}
		else
			CHECK(rc == DM_ESUB && got.n == 0);
		CHECK(file_has(path, "GET /b/derived/v1/t/small.zst", &ng) && ng == 3);
		dm_buf_free(&got);
		kill(pid, SIGTERM);
		waitpid(pid, NULL, 0);
	}

	pid = fake_s3(d2, "bad_complete", port + 1);
	if (pid) {
		snprintf(r.endpoint, sizeof r.endpoint, "http://127.0.0.1:%d", port + 1);
		CHECK(dm_r2_put_verified(&r, "derived/v1/t/shard.zst", file, "", md5, &e) == DM_ESUB);
		CHECK(strstr(e.msg, "multipart complete failed") != NULL);
		snprintf(path, sizeof path, "%s/requests.log", d2);
		CHECK(file_has(path, "DELETE /b/derived/v1/t/shard.zst?uploadId=u%2B1%2Fx", NULL));
		kill(pid, SIGTERM);
		waitpid(pid, NULL, 0);
	}
	else
		CHECK(!"fake S3 server did not start");
	free(data);
	env_restore(saved);
}

// probe: one pack of two frames and its index, then a HEAD and a ranged GET of frame two
static void test_probe(void) {
	if (!getenv("DM_R2_PROBE")) {
		fprintf(stderr, "  skip: DM_R2_PROBE not set (live R2 probe)\n");
		return;
	}
	dm_r2 r;
	dm_error e = {0};
	CHECK(dm_r2_init(&r, &e) == DM_OK);
	char dir[64], pack[128], key[160], ikey[180], md5[33];
	snprintf(dir, sizeof dir, "/tmp/io-probe-%ld", (long) time(NULL));
	mkdir(dir, 0700);
	snprintf(pack, sizeof pack, "%s/pack.zst", dir);

	uint8_t a[5000], b[9000];
	for (size_t i = 0; i < sizeof a; i++) a[i] = (uint8_t) (i * 13);
	for (size_t i = 0; i < sizeof b; i++) b[i] = (uint8_t) (i * 29 + 7);
	dm_pack* p = NULL;
	CHECK(dm_pack_open(pack, 6, &p, &e) == DM_OK);
	uint64_t off[2], clen[2];
	CHECK(dm_pack_add(p, "a", a, sizeof a, "", &off[0], &clen[0], &e) == DM_OK);
	CHECK(dm_pack_add(p, "b", b, sizeof b, "", &off[1], &clen[1], &e) == DM_OK);
	CHECK(dm_pack_seal(p, &e) == DM_OK);

	snprintf(key, sizeof key, "%s_probe/%s/pack.zst", r.prefix, strrchr(dir, '-') + 1);
	snprintf(ikey, sizeof ikey, "%s.idx.tsv.zst", key);
	const char* meta = "schema=1\nengine=io-lane\nkind=probe\n";
	int rc = dm_r2_put_verified(&r, key, pack, meta, md5, &e);
	CHECK(rc == DM_OK);
	if (rc) fprintf(stderr, "  probe error: %s\n", e.msg);
	char idx[PATH_MAX];
	snprintf(idx, sizeof idx, "%s.idx.tsv.zst", pack);
	char idx_md5[33];
	rc = dm_r2_put_verified(&r, ikey, idx, meta, idx_md5, &e);
	CHECK(rc == DM_OK);
	if (rc) fprintf(stderr, "  probe error: %s\n", e.msg);

	int64_t size = -1;
	char etag[65] = "";
	struct stat sb;
	stat(pack, &sb);
	CHECK(dm_r2_head(&r, key, &size, etag, &e) == DM_OK && size == (int64_t) sb.st_size);
	CHECK(!strcmp(etag, md5));

	dm_buf range = {0};
	CHECK(dm_r2_get_range(&r, key, off[1], clen[1], &range, &e) == DM_OK);
	uint8_t* dec = malloc(sizeof b);
	size_t n = dec ? ZSTD_decompress(dec, sizeof b, range.p, range.n) : 0;
	CHECK(n == sizeof b && dec && !memcmp(dec, b, sizeof b));
	free(dec);
	dm_buf_free(&range);
	printf("  probe objects: %s, %s\n", key, ikey);
}

int main(void) {
	test_offline();
	test_multipart();
	test_probe();
	printf("test_upload: %d checks, %d failed\n", checks, fails);
	return fails ? 1 : 0;
}
