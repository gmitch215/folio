#include "engine.h"

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define STRIDE 8u
#define POOL_RECORD 16416
#define POOL_HEADER 32
#define SYN_KINDS 6

typedef struct rec_hdr {
	uint32_t image;
	uint32_t index;
	uint8_t flags; // 1 parent, 2 module
	uint8_t minm;  // native minimum member id, ties to the lower id
	uint8_t pad[2];
	uint16_t cost[8]; // dm_codec_cost per member in member_id order; 4100 is not applicable
	uint8_t pad2[4];
} rec_hdr;

_Static_assert(sizeof(rec_hdr) == 32, "rec_hdr must stay 32 bytes");

static const int member_id[8] = {0, 1, 2, 3, 11, 12, 13, 14};
static const char* syn_name[SYN_KINDS] = {"zero", "const", "w32", "w64", "text", "random"};
static const uint32_t syn_count[SYN_KINDS] = {500, 1000, 2000, 2000, 1000, 1000};

static FILE* out;
static FILE* srcs;
static uint64_t nrec;
static uint8_t cbuf[DM_PAGE];
static uint8_t pbuf[DM_PAGE];
static uint8_t mbuf[DM_PAGE];

static void die(const char* what) {
	perror(what);
	exit(1);
}

static void emit(
	uint32_t image, uint32_t index, const uint8_t* cur, const uint8_t* parent, const uint8_t* module
) {
	dm_codec_ctx c;
	memset(&c, 0, sizeof c);
	c.page = index;
	c.lag_c = 3;
	c.parent = parent;
	c.module = module;

	rec_hdr h;
	memset(&h, 0, sizeof h);
	h.image = image;
	h.index = index;
	h.flags = (uint8_t) ((parent ? 1 : 0) | (module ? 2 : 0));
	int best = 0, bestc = 1 << 30;
	for (int k = 0; k < 8; k++) {
		int cost = dm_codec_cost(member_id[k], cur, &c);
		h.cost[k] = (uint16_t) cost;
		if (member_id[k] == 2 && !module) continue;
		if (member_id[k] == 3 && !parent) continue;
		if (member_id[k] != 14 && cost >= (int) (DM_PAGE + 4))
			continue; // 4100 is a refusal, except raw
		if (cost < bestc) {
			bestc = cost;
			best = k;
		}
	}
	h.minm = (uint8_t) member_id[best];
	if (fwrite(&h, sizeof h, 1, out) != 1) die("write header");
	if (fwrite(cur, 1, DM_PAGE, out) != DM_PAGE) die("write page");
	if (parent && fwrite(parent, 1, DM_PAGE, out) != DM_PAGE) die("write parent");
	if (module && fwrite(module, 1, DM_PAGE, out) != DM_PAGE) die("write module");
	nrec++;
}

static int read_page(int fd, uint64_t off, uint8_t* dst) {
	return pread(fd, dst, DM_PAGE, (off_t) off) == (ssize_t) DM_PAGE ? 0 : -1;
}

static int is_zero(const uint8_t* p) {
	for (uint32_t i = 0; i < DM_PAGE; i++)
		if (p[i]) return 0;
	return 1;
}

static uint64_t rs = 0x9e3779b97f4a7c15ull;

static uint64_t rnd(void) {
	uint64_t z = (rs += 0x9e3779b97f4a7c15ull);
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	return z ^ (z >> 31);
}

static void mutate(const uint8_t* src, uint8_t* dst) {
	memcpy(dst, src, DM_PAGE);
	for (int k = 0; k < 64; k++) dst[rnd() % DM_PAGE] = (uint8_t) rnd();
}

static void chain_images(const char* list) {
	FILE* il = fopen(list, "r");
	if (!il) die("open images list");
	char chain[256], path[4096], prevchain[256] = "";
	int full = 0;
	uint32_t id = 0, prevpages = 0;
	int prevfd = -1;
	while (fscanf(il, "%255s %4095s %d", chain, path, &full) == 3) {
		int fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0) die(path);
		struct stat st;
		if (fstat(fd, &st) != 0) die("fstat");
		if (st.st_size <= 0 || st.st_size % DM_PAGE) {
			fprintf(stderr, "%s: size is not whole pages\n", path);
			exit(1);
		}
		uint32_t npages = (uint32_t) (st.st_size / DM_PAGE);
		if (strcmp(chain, prevchain) != 0 && prevfd >= 0) {
			close(prevfd);
			prevfd = -1;
		}
		fprintf(srcs, "%u\t%s\t%s\n", id, chain, path);
		for (uint32_t p = 0; p < npages; p++) {
			if (read_page(fd, (uint64_t) p * DM_PAGE, cbuf)) die("read page");
			if (p % STRIDE != 0) {
				if (!full || is_zero(cbuf)) continue;
			}
			const uint8_t* parent = NULL;
			if (prevfd >= 0 && p < prevpages) {
				if (read_page(prevfd, (uint64_t) p * DM_PAGE, pbuf)) die("read parent");
				parent = pbuf;
			}
			emit(id, p, cbuf, parent, NULL);
		}
		if (prevfd >= 0) close(prevfd);
		prevfd = fd;
		prevpages = npages;
		snprintf(prevchain, sizeof prevchain, "%s", chain);
		id++;
	}
	if (prevfd >= 0) close(prevfd);
	fclose(il);
}

static void pool_records(const char* path, uint32_t id0) {
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) die(path);
	struct stat st;
	if (fstat(fd, &st) != 0) die("fstat pool");
	if (st.st_size % POOL_RECORD) {
		fprintf(stderr, "%s: size is not whole records\n", path);
		exit(1);
	}
	uint64_t n = (uint64_t) st.st_size / POOL_RECORD;
	fprintf(srcs, "%u\tpool-split0\t%s\n", id0, path);
	fprintf(srcs, "%u\tpool-split1\t%s\n", id0 + 1, path);
	uint8_t hdr[POOL_HEADER];
	for (uint64_t i = 0; i < n; i++) {
		uint64_t off = i * POOL_RECORD;
		if (pread(fd, hdr, POOL_HEADER, (off_t) off) != POOL_HEADER) die("read pool header");
		uint8_t split = hdr[23];
		if (split > 1) continue; // the frozen test split is never read past its header
		uint32_t page;
		memcpy(&page, hdr + 12, 4);
		int hp = hdr[28] != 0, hm = hdr[29] != 0;
		if (read_page(fd, off + POOL_HEADER, cbuf)) die("read pool cur");
		const uint8_t *parent = NULL, *module = NULL;
		if (hp) {
			if (read_page(fd, off + POOL_HEADER + 2 * DM_PAGE, pbuf)) die("read pool parent");
			parent = pbuf;
		}
		if (hm) {
			if (read_page(fd, off + POOL_HEADER + 3 * DM_PAGE, mbuf)) die("read pool module");
			module = mbuf;
		}
		emit(id0 + split, page, cbuf, parent, module);
	}
	close(fd);
}

static void synthetic(uint32_t id0) {
	for (int k = 0; k < SYN_KINDS; k++) {
		uint32_t id = id0 + (uint32_t) k;
		fprintf(srcs, "%u\tsynthetic-%s\tgenerated\n", id, syn_name[k]);
		uint8_t base[DM_PAGE], var1[DM_PAGE], var2[DM_PAGE];
		for (uint32_t i = 0; i < syn_count[k]; i++) {
			if (k == 0) {
				memset(base, 0, sizeof base);
			}
			else if (k == 1) {
				memset(base, (int) (rnd() & 0xff), sizeof base);
			}
			else if (k == 2 || k == 3) {
				uint32_t w = k == 2 ? 4 : 8;
				uint64_t b = rnd(), step = 1 + rnd() % 16;
				for (uint32_t j = 0; j < DM_PAGE / w; j++) {
					uint64_t v = b + (uint64_t) j * step;
					if (rnd() % 4 == 0) v += rnd() % 256;
					memcpy(base + (size_t) j * w, &v, w);
				}
			}
			else if (k == 4) {
				static const char alpha[] =
					"abcdefghijklmnopqrstuvwxyz ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.,\n";
				for (uint32_t j = 0; j < DM_PAGE; j++)
					base[j] = (uint8_t) alpha[rnd() % (sizeof alpha - 1)];
			}
			else {
				for (uint32_t j = 0; j < DM_PAGE; j++) base[j] = (uint8_t) rnd();
			}
			mutate(base, var1);
			mutate(base, var2);
			emit(id, i, base, NULL, NULL);
			emit(id, i, base, var1, NULL);
			emit(id, i, base, NULL, var2);
			emit(id, i, base, var1, var2);
		}
	}
}

int main(int argc, char** argv) {
	if (argc != 4) {
		fprintf(stderr, "usage: f1ref <out.bin> <images.tsv> <pool.bin>\n");
		return 2;
	}
	char spath[4200];
	snprintf(spath, sizeof spath, "%s.sources.tsv", argv[1]);
	out = fopen(argv[1], "wb");
	srcs = fopen(spath, "w");
	if (!out || !srcs) die("open output");

	chain_images(argv[2]);
	uint32_t nimg = 0;
	{
		FILE* il = fopen(argv[2], "r");
		char c[256], p[4096];
		int f;
		while (il && fscanf(il, "%255s %4095s %d", c, p, &f) == 3) nimg++;
		if (il) fclose(il);
	}
	pool_records(argv[3], nimg);
	synthetic(nimg + 2);
	if (fclose(out) != 0 || fclose(srcs) != 0) die("close");
	fprintf(stderr, "records %llu\n", (unsigned long long) nrec);
	return 0;
}
