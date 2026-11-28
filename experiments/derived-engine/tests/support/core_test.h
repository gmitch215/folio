#ifndef CORE_TEST_H
#define CORE_TEST_H

#include "../../src/core/safeio.h"
#include "../../src/core/util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int t_n, t_f;

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		t_n++;                                                                                     \
		if (!(c)) {                                                                                \
			t_f++;                                                                                 \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
		}                                                                                          \
	} while (0)

static int t_done(const char* name) {
	printf("%s: %d checks, %d failed\n", name, t_n, t_f);
	return t_f ? 1 : 0;
}

// a fresh ROOT under DM_TEST_PREFIX (core/tmp), initialised as the engine root
static void make_root(char* out, size_t n) {
	// no test may reach R2, whatever the shell exports
	unsetenv("CLOUDFLARE_ACCOUNT_ID");
	unsetenv("CLOUDFLARE_R2_KEY_ID");
	unsetenv("CLOUDFLARE_R2_SECRET_ACCESS_KEY");
	unsetenv("CLOUDFLARE_API_TOKEN");
	const char* base = getenv("DM_TEST_TMP");
	char b[512];
	if (!base) {
		snprintf(b, sizeof b, "%s/integration/tmp", DM_TEST_PREFIX);
		base = b;
	}
	dm_error e;
	if (dm_mkdir_p(base, &e)) {
		fprintf(stderr, "make_root: %s\n", e.msg);
		exit(2);
	}
	char tmpl[600];
	snprintf(tmpl, sizeof tmpl, "%s/t.XXXXXX", base);
	if (!mkdtemp(tmpl)) {
		perror("mkdtemp");
		exit(2);
	}
	if (dm_root_init(tmpl, &e)) {
		fprintf(stderr, "make_root: %s\n", e.msg);
		exit(2);
	}
	snprintf(out, n, "%s", dm_root());
}

__attribute__((unused)) static int exists(const char* p) {
	struct stat st;
	return lstat(p, &st) == 0;
}

__attribute__((unused)) static void put_file(const char* path, const char* text) {
	FILE* f = fopen(path, "w");
	if (!f) {
		perror(path);
		exit(2);
	}
	fputs(text, f);
	fclose(f);
}

#endif
