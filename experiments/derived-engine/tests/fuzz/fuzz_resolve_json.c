#define _GNU_SOURCE
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"
#include "io.h"
#include "util.h"

// set by resolve.c under DM_TEST: an uncached request fails instead of reaching the network
extern int dm_test_offline;

static char cache_dir[PATH_MAX];

static int count_item(void* u, const dm_item* it) {
	(void) it;
	(*(size_t*) u)++;
	return 0;
}

// the cache key and the variant follow resolve.c's npm path: "abbrev" unless versions is last:N
static void put_cached(const char* variant, const char* url, const uint8_t* body, size_t n) {
	char key[4200], hex[65], bp[PATH_MAX], cp[PATH_MAX];
	snprintf(key, sizeof key, "%s\n%s", variant, url);
	dm_sha256_hex(key, strlen(key), hex);
	snprintf(bp, sizeof bp, "%s/%s.body", cache_dir, hex);
	snprintf(cp, sizeof cp, "%s/%s.code", cache_dir, hex);
	dm_error err;
	if (dm_write_file(bp, body, n, &err) != DM_OK) abort();
	if (dm_write_file(cp, "200\n", 4, &err) != DM_OK) abort();
}

int LLVMFuzzerInitialize(int* argc, char*** argv) {
	(void) argc;
	(void) argv;
	dm_test_offline = 1;
	snprintf(cache_dir, sizeof cache_dir, "/tmp/dm-fuzz-resolve-XXXXXX");
	if (!mkdtemp(cache_dir)) abort();
	return 0;
}

// byte 0 picks versions (latest, all, last:3, last:12), mode and scan_js; the rest is the registry
// document that gets cached for the package
int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
	if (size < 1) return 0;
	static const char* vers[4] = {"latest", "all", "last:3", "last:12"};
	const char* versions = vers[data[0] & 3];
	const char* mode = data[0] & 4 ? "tarball" : "wasm-files";
	const char* scan_js = data[0] & 8 ? "true" : "false";
	const char* variant = strncmp(versions, "last:", 5) ? "abbrev" : "full";
	const char* url = "https://registry.npmjs.org/fz-pkg";

	put_cached(variant, url, data + 1, size - 1);

	dm_kv kv[4] = {
		{"package", "fz-pkg"}, {"versions", versions}, {"mode", mode}, {"scan_js", scan_js}
	};
	dm_source src;
	memset(&src, 0, sizeof src);
	strcpy(src.id, "fz");
	strcpy(src.kind, "npm");
	strcpy(src.lineage, "package");
	src.nkv = 4;
	src.kv = kv;

	size_t items = 0;
	dm_error err;
	memset(&err, 0, sizeof err);
	dm_resolve_source(&src, cache_dir, count_item, &items, &err);
	return 0;
}
