// Packs: independent zstd frames, a TSV index, and a reader that range-reads one frame alone.
#include "../../src/core/io.h"
#include "../../src/core/util.h"
#include "../../vendor/zstd/lib/zstd.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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

typedef struct frame {
	char name[32];
	uint8_t* data;
	size_t len;
	uint64_t off, clen;
} frame;

// reads one frame with pread and decodes it alone; returns malloc'd bytes or NULL
static uint8_t* read_alone(const char* pack, uint64_t off, uint64_t clen, size_t len) {
	int fd = open(pack, O_RDONLY);
	if (fd < 0) return NULL;
	uint8_t *z = malloc(clen), *out = malloc(len ? len : 1);
	ssize_t r = pread(fd, z, clen, (off_t) off);
	close(fd);
	if (!z || !out || r != (ssize_t) clen) {
		free(z), free(out);
		return NULL;
	}
	size_t got = ZSTD_decompress(out, len ? len : 1, z, clen);
	free(z);
	if (ZSTD_isError(got) || got != len) {
		free(out);
		return NULL;
	}
	return out;
}

static void test_round_trip(void) {
	char pack[300];
	snprintf(pack, sizeof pack, "%s/p.zst", base);
	dm_error e = {0};
	dm_pack* p = NULL;
	CHECK(dm_pack_open(pack, 3, &p, &e) == DM_OK);
	if (!p) return;

	frame f[4];
	memset(f, 0, sizeof f);
	snprintf(f[0].name, sizeof f[0].name, "bin-a");
	snprintf(f[1].name, sizeof f[1].name, "bin-b");
	snprintf(f[2].name, sizeof f[2].name, "empty");
	snprintf(f[3].name, sizeof f[3].name, "bin-d");
	size_t sizes[4] = {10, 70000, 0, 4096};
	for (int i = 0; i < 4; i++) {
		f[i].len = sizes[i];
		f[i].data = malloc(sizes[i] ? sizes[i] : 1);
		for (size_t j = 0; j < sizes[i]; j++) f[i].data[j] = (uint8_t) (j * 31 + (unsigned) i);
		CHECK(
			dm_pack_add(
				p, f[i].name, f[i].data, f[i].len, i == 1 ? "extra-col" : "", &f[i].off, &f[i].clen,
				&e
			) == DM_OK
		);
	}
	CHECK(dm_pack_bytes(p) == f[3].off + f[3].clen);
	CHECK(f[1].off == f[0].clen && f[2].off == f[1].off + f[1].clen);
	CHECK(dm_pack_add(p, "bad\tname", f[0].data, 1, "", NULL, NULL, &e) == DM_EINVAL);
	CHECK(dm_pack_seal(p, &e) == DM_OK);

	// the second frame is read alone and matches
	uint8_t* got = read_alone(pack, f[1].off, f[1].clen, f[1].len);
	CHECK(got && memcmp(got, f[1].data, f[1].len) == 0);
	free(got);
	got = read_alone(pack, f[3].off, f[3].clen, f[3].len);
	CHECK(got && memcmp(got, f[3].data, f[3].len) == 0);
	free(got);

	// the index lists each frame with its offset, compressed length and length
	char idx[320];
	snprintf(idx, sizeof idx, "%s.idx.tsv.zst", pack);
	dm_buf z = {0};
	CHECK(dm_read_file(idx, &z, 0, &e) == DM_OK);
	unsigned long long dsz = ZSTD_getFrameContentSize(z.p, z.n);
	uint8_t* tsv = malloc(dsz + 1);
	size_t tn = tsv ? ZSTD_decompress(tsv, dsz, z.p, z.n) : 0;
	CHECK(tsv && !ZSTD_isError(tn));
	if (tsv) tsv[tn] = 0;
	char want[200];
	snprintf(
		want, sizeof want, "bin-b\t%llu\t%llu\t70000\textra-col\n", (unsigned long long) f[1].off,
		(unsigned long long) f[1].clen
	);
	CHECK(tsv && strstr((char*) tsv, want) != NULL);
	CHECK(tsv && strncmp((char*) tsv, "name\toffset\tclen\tlen\textra\n", 27) == 0);
	free(tsv);
	dm_buf_free(&z);

	CHECK(dm_pack_open(pack, 3, &p, &e) == DM_EREFUSE);
	for (int i = 0; i < 4; i++) free(f[i].data);
}

// a frame over 8 MiB goes through zstd's workers (the build must define ZSTD_MULTITHREAD) and stays
// a standard frame with its content size, read back alone
static void test_large_frame(void) {
	ZSTD_CCtx* cc = ZSTD_createCCtx();
	CHECK(cc && !ZSTD_isError(ZSTD_CCtx_setParameter(cc, ZSTD_c_nbWorkers, 4)));
	ZSTD_freeCCtx(cc);
	char pack[300];
	snprintf(pack, sizeof pack, "%s/big.zst", base);
	size_t len = 12u << 20;
	uint8_t* data = malloc(len);
	for (size_t i = 0; i < len; i++) data[i] = (uint8_t) ((i * 2654435761u) >> 13 ^ (i >> 16));
	dm_pack* p = NULL;
	dm_error e = {0};
	uint64_t off = 0, clen = 0;
	CHECK(dm_pack_open(pack, 15, &p, &e) == DM_OK);
	CHECK(dm_pack_add(p, "big", data, len, "-", &off, &clen, &e) == DM_OK);
	CHECK(dm_pack_seal(p, &e) == DM_OK);
	int fd = open(pack, O_RDONLY);
	uint8_t* z = malloc(clen);
	CHECK(fd >= 0 && pread(fd, z, clen, (off_t) off) == (ssize_t) clen);
	if (fd >= 0) close(fd);
	CHECK(ZSTD_getFrameContentSize(z, clen) == len);
	free(z);
	uint8_t* back = read_alone(pack, off, clen, len);
	CHECK(back && !memcmp(back, data, len));
	free(back);
	free(data);
}

int main(void) {
	snprintf(base, sizeof base, "/tmp/io-pack-XXXXXX");
	if (!mkdtemp(base)) return 1;
	test_round_trip();
	test_large_frame();
	printf("test_pack: %d checks, %d failed\n", checks, fails);
	return fails ? 1 : 0;
}
