#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "engine.h"

// the loader takes a path, so each input is written to a memfd and opened through /proc
static int mfd = -1;

int LLVMFuzzerInitialize(int* argc, char*** argv) {
	(void) argc;
	(void) argv;
	mfd = memfd_create("dm-fuzz-coredump", 0);
	return mfd < 0 ? 1 : 0;
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
	if (ftruncate(mfd, 0) != 0 || lseek(mfd, 0, SEEK_SET) < 0) abort();
	if (size && write(mfd, data, size) != (ssize_t) size) abort();
	char path[64];
	snprintf(path, sizeof path, "/proc/self/fd/%d", mfd);

	dm_mem m;
	memset(&m, 0, sizeof m);
	dm_error err;
	memset(&err, 0, sizeof err);
	if (dm_coredump_load(path, &m, &err) == DM_OK) {
		if (m.npages != m.size / DM_PAGE) abort();
		dm_mem_free(&m);
	}
	return 0;
}
