#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

#include "engine.h"
#include "io.h"

// dm_corpus_parse takes a path, so each input is written to a memfd and opened through /proc
static int mfd = -1;

int LLVMFuzzerInitialize(int* argc, char*** argv) {
	(void) argc;
	(void) argv;
	mfd = memfd_create("dm-fuzz-corpus", 0);
	return mfd < 0 ? 1 : 0;
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
	if (ftruncate(mfd, 0) != 0 || lseek(mfd, 0, SEEK_SET) < 0) abort();
	if (size && write(mfd, data, size) != (ssize_t) size) abort();
	char path[64];
	snprintf(path, sizeof path, "/proc/self/fd/%d", mfd);

	dm_corpus* c = NULL;
	dm_error err;
	memset(&err, 0, sizeof err);
	if (dm_corpus_parse(path, &c, &err) == DM_OK && c) {
		for (size_t i = 0; i < c->nsources; i++) {
			if (c->sources[i].nkv && !c->sources[i].kv) abort();
		}
	}
	dm_corpus_free(c);
	return 0;
}
