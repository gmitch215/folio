#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "engine.h"

// a module with one memory and nothing else: dlmalloc reads the static segments when s is set
static const uint8_t minimal_wasm[] = {0x00, 'a',  's',  'm',  0x01, 0x00, 0x00,
									   0x00, 0x05, 0x03, 0x01, 0x00, 0x01};
static dm_static* fixed_s;
static int mfd = -1;

int LLVMFuzzerInitialize(int* argc, char*** argv) {
	(void) argc;
	(void) argv;
	dm_error err;
	memset(&err, 0, sizeof err);
	if (dm_static_analyze(minimal_wasm, sizeof minimal_wasm, &fixed_s, &err) != DM_OK) abort();
	mfd = memfd_create("dm-fuzz-alloc", 0);
	return mfd < 0 ? 1 : 0;
}

// ranges: [start, end) inside the memory, non-empty, sorted, disjoint; dead_bytes is their sum
static void check_map(const dm_mem* m, const dm_alloc_map* a) {
	uint64_t prev = 0, dead = 0;
	for (size_t i = 0; i < a->nranges; i++) {
		uint64_t s = a->ranges[i][0], e = a->ranges[i][1];
		if (s >= e || e > m->size || s < prev) abort();
		prev = e;
		dead += e - s;
	}
	if (dead != a->dead_bytes) abort();
	prev = 0;
	for (size_t i = 0; i < a->nblocks; i++) {
		uint64_t s = a->blocks[i][0], e = a->blocks[i][1];
		if (s > e || e > m->size || s < prev) abort();
		prev = s;
	}
}

// byte 0: bit 0 passes the static analysis of the fixed module, bit 1 reads the rest as a
// coredump; otherwise byte 1 picks a memory of 1..8 * 64 KiB and the rest is its raw image
int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
	if (size < 2) return 0;
	dm_static* s = data[0] & 1 ? fixed_s : NULL;
	dm_mem m;
	memset(&m, 0, sizeof m);
	dm_error err;
	memset(&err, 0, sizeof err);

	if (data[0] & 2) {
		if (ftruncate(mfd, 0) != 0 || lseek(mfd, 0, SEEK_SET) < 0) abort();
		if (write(mfd, data + 1, size - 1) != (ssize_t) (size - 1)) abort();
		char path[64];
		snprintf(path, sizeof path, "/proc/self/fd/%d", mfd);
		if (dm_coredump_load(path, &m, &err) != DM_OK) return 0;
	}
	else {
		uint64_t bytes = 65536ull * (1 + (data[1] & 7));
		if (dm_mem_init(&m, bytes) != DM_OK) return 0;
		const uint8_t* src = data + 2;
		size_t left = size - 2;
		for (uint64_t off = 0; off < bytes && left; off += DM_PAGE) {
			size_t take = left < DM_PAGE ? left : DM_PAGE;
			uint8_t* pg = dm_mem_page_rw(&m, (uint32_t) (off / DM_PAGE));
			if (!pg) abort();
			memcpy(pg, src, take);
			src += take;
			left -= take;
		}
	}

	dm_alloc_map a;
	memset(&a, 0, sizeof a);
	if (dm_alloc_recognize(&m, s, &a, &err) == DM_OK) check_map(&m, &a);
	dm_alloc_map_free(&a);
	dm_mem_free(&m);
	return 0;
}
