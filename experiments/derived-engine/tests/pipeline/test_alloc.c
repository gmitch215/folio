#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>

#include "engine.h"

static uint64_t rs = 0x2545F4914F6CDD1Dull;

static uint32_t rnd(void) {
	rs ^= rs << 13;
	rs ^= rs >> 7;
	rs ^= rs << 17;
	return (uint32_t) (rs >> 11);
}

static int checks = 0, failures = 0;

#define CHECK(cond, ...)                                                                           \
	do {                                                                                           \
		checks++;                                                                                  \
		if (!(cond)) {                                                                             \
			failures++;                                                                            \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                   \
			fprintf(stderr, __VA_ARGS__);                                                          \
			fputc('\n', stderr);                                                                   \
		}                                                                                          \
	} while (0)

static void put32(dm_mem* m, uint64_t off, uint32_t v) {
	uint8_t* pg = dm_mem_page_rw(m, (uint32_t) (off / DM_PAGE));
	for (int j = 0; j < 4; j++) pg[(off % DM_PAGE) + j] = (uint8_t) (v >> (8 * j));
}

static void fill_bytes(dm_mem* m, uint64_t from, uint64_t to, int junk) {
	for (uint64_t i = from; i < to; i++) {
		uint8_t* pg = dm_mem_page_rw(m, (uint32_t) (i / DM_PAGE));
		pg[i % DM_PAGE] = junk ? (uint8_t) (rnd() | 1) : 0;
	}
}

typedef struct {
	uint64_t ranges[1024][2];
	int n;
	uint64_t blocks[1024][2];
	int nb;
	int nfree;
	uint64_t last, corrupt_end;
} planted;

#define TL_MAGIC 0x54494d00u
#define TL_BLOCKS 40

// tinyimg-style list: 16-byte headers, contiguous blocks, zero tail; free payloads hold stale
// headers
static void build_tinyimg(dm_mem* m, int corrupt_at, planted* want) {
	uint64_t h = 0x100, prev = 0;
	want->n = 0;
	want->nb = 0;
	for (int k = 0; k < TL_BLOCKS; k++) {
		uint32_t size = 16 + (rnd() % 60) * 16;
		int is_free = (rnd() % 3) == 0;
		uint64_t end = h + 16 + size;
		uint64_t next = k == TL_BLOCKS - 1 ? 0 : end;
		put32(m, h, (uint32_t) prev);
		put32(m, h + 4, (uint32_t) next);
		put32(m, h + 8, size);
		put32(m, h + 12, TL_MAGIC | (is_free ? 1u : 0u));
		if (is_free) {
			fill_bytes(m, h + 16, end, 0);
			// a header-looking record in dead payload; no valid chain reaches it
			put32(m, h + 16 + 12, TL_MAGIC | 1u);
			want->ranges[want->n][0] = h + 16;
			want->ranges[want->n][1] = end;
			want->n++;
		}
		else {
			fill_bytes(m, h + 16, end, 1);
			want->blocks[want->nb][0] = h + 16;
			want->blocks[want->nb][1] = end;
			want->nb++;
		}
		if (k == corrupt_at) put32(m, h, 0x12345678u);
		prev = h;
		h = end;
	}
}

static void check_ranges(const dm_alloc_map* a, const planted* want, const char* what) {
	CHECK(
		a->nblocks == (size_t) want->nb, "%s: %zu live blocks, planted %d", what, a->nblocks,
		want->nb
	);
	for (int i = 0; i < want->nb && i < (int) a->nblocks; i++) {
		CHECK(
			a->blocks[i][0] == want->blocks[i][0] && a->blocks[i][1] == want->blocks[i][1],
			"%s: live block %d [%llu,%llu) planted [%llu,%llu)", what, i,
			(unsigned long long) a->blocks[i][0], (unsigned long long) a->blocks[i][1],
			(unsigned long long) want->blocks[i][0], (unsigned long long) want->blocks[i][1]
		);
	}
	CHECK(a->nranges == (size_t) want->n, "%s: %zu ranges, planted %d", what, a->nranges, want->n);
	for (int i = 0; i < want->n && i < (int) a->nranges; i++) {
		CHECK(
			a->ranges[i][0] == want->ranges[i][0] && a->ranges[i][1] == want->ranges[i][1],
			"%s: range %d [%llu,%llu) planted [%llu,%llu)", what, i,
			(unsigned long long) a->ranges[i][0], (unsigned long long) a->ranges[i][1],
			(unsigned long long) want->ranges[i][0], (unsigned long long) want->ranges[i][1]
		);
	}
}

static void test_tinyimg(void) {
	dm_error err = {0};
	dm_mem m;
	dm_mem_init(&m, 64 * 1024);
	planted want;
	build_tinyimg(&m, -1, &want);
	dm_alloc_map a;
	int rc = dm_alloc_recognize(&m, NULL, &a, &err);
	CHECK(rc == DM_OK, "tinyimg recognize rc %d", rc);
	CHECK(
		strcmp(a.family, "tinyimg-list") == 0, "tinyimg family '%s' conf %.3f", a.family,
		a.confidence
	);
	check_ranges(&a, &want, "tinyimg");
	dm_alloc_map_free(&a);
	dm_mem_free(&m);

	dm_mem r;
	dm_mem_init(&r, 64 * 1024);
	for (uint64_t i = 0; i < 64 * 1024; i++)
		dm_mem_page_rw(&r, (uint32_t) (i / DM_PAGE))[i % DM_PAGE] = (uint8_t) rnd();
	dm_alloc_map b;
	rc = dm_alloc_recognize(&r, NULL, &b, &err);
	CHECK(
		rc == DM_OK && strcmp(b.family, "none") == 0 && b.nranges == 0 && b.dead_bytes == 0,
		"random bytes gave family '%s' with %zu ranges", b.family, b.nranges
	);
	dm_alloc_map_free(&b);
	dm_mem_free(&r);

	dm_mem c;
	dm_mem_init(&c, 64 * 1024);
	planted cw;
	build_tinyimg(&c, 4, &cw);
	dm_alloc_map d;
	rc = dm_alloc_recognize(&c, NULL, &d, &err);
	CHECK(
		rc == DM_OK && strcmp(d.family, "none") == 0 && d.nranges == 0,
		"corrupted chain gave family '%s' with %zu ranges", d.family, d.nranges
	);
	dm_alloc_map_free(&d);
	dm_mem_free(&c);
}

// dlmalloc-style: prev_foot, head = size | PINUSE (bit 0) | CINUSE (bit 1); the last chunk is free
static void build_dl(dm_mem* m, uint64_t start, uint64_t len, int corrupt_at, planted* want) {
	uint64_t c = start, prev_size = 0;
	int prev_inuse = 1, k = 0;
	want->n = 0;
	want->nb = 0;
	want->nfree = 0;
	want->corrupt_end = 0;
	while (len - c >= 16) {
		uint64_t room = len - c;
		uint64_t size = 16 + (rnd() % 48) * 8;
		if (size > room || room - size < 16) size = room;
		int cinuse = size == room ? 0 : (int) (rnd() % 3 != 0);
		uint32_t head = (uint32_t) size | (uint32_t) prev_inuse | (uint32_t) (cinuse << 1);
		put32(m, c, (uint32_t) prev_size);
		put32(m, c + 4, head);
		want->last = c;
		if (cinuse) {
			fill_bytes(m, c + 8, c + size, 1);
			want->blocks[want->nb][0] = c + 8;
			want->blocks[want->nb][1] = c + size;
			want->nb++;
		}
		else {
			want->nfree++;
			fill_bytes(m, c + 16, c + size, 0);
			if (size > 16) {
				want->ranges[want->n][0] = c + 16;
				want->ranges[want->n][1] = c + size;
				want->n++;
			}
			if (c + size < len) put32(m, c + size, (uint32_t) size);
		}
		if (k == corrupt_at) {
			put32(m, c + 4, head ^ 0x2u);
			want->corrupt_end = c + size;
		}
		prev_inuse = cinuse;
		prev_size = size;
		c += size;
		k++;
	}
}

static void test_dlmalloc(void) {
	dm_error err = {0};
	dm_mem m;
	dm_mem_init(&m, 64 * 1024);
	planted want;
	build_dl(&m, 0x200, 64 * 1024, -1, &want);
	dm_alloc_map a;
	int rc = dm_alloc_recognize(&m, NULL, &a, &err);
	CHECK(rc == DM_OK, "dlmalloc recognize rc %d", rc);
	CHECK(
		strcmp(a.family, "dlmalloc") == 0, "dlmalloc family '%s' conf %.3f", a.family, a.confidence
	);
	check_ranges(&a, &want, "dlmalloc");
	dm_alloc_map_free(&a);
	dm_mem_free(&m);

	dm_mem c;
	dm_mem_init(&c, 64 * 1024);
	planted cw;
	build_dl(&c, 0x200, 64 * 1024, 3, &cw);
	dm_alloc_map d;
	rc = dm_alloc_recognize(&c, NULL, &d, &err);
	CHECK(rc == DM_OK, "corrupted dlmalloc rc %d", rc);
	// the corrupt chunk and everything before it stay live; a chain may start after it
	for (size_t i = 0; i < d.nranges; i++)
		CHECK(
			d.ranges[i][0] >= cw.corrupt_end,
			"corrupted dlmalloc: dead range at %llu before the corruption",
			(unsigned long long) d.ranges[i][0]
		);
	for (size_t i = 0; i < d.nblocks; i++)
		CHECK(
			d.blocks[i][0] >= cw.corrupt_end,
			"corrupted dlmalloc: live block at %llu before the corruption",
			(unsigned long long) d.blocks[i][0]
		);
	dm_alloc_map_free(&d);
	dm_mem_free(&c);
}

// emscripten layout: data, then a stack of junk that holds one chance two-chunk pattern, then the
// heap
#define EM_SP 0x10000ull
#define EM_LEN (EM_SP + 64ull * 1024)

static void census_checks(
	const dm_alloc_map* a, const planted* want, uint64_t span_end, const char* what
);

static void test_emscripten_stack(void) {
	dm_error err = {0};
	dm_mem m;
	dm_mem_init(&m, EM_LEN);
	fill_bytes(&m, 0, EM_SP, 1);
	put32(&m, 0x2000, 0);
	put32(&m, 0x2004, 35);
	put32(&m, 0x2020, 0);
	put32(&m, 0x2024, 35);
	planted want;
	build_dl(&m, EM_SP, EM_LEN, -1, &want);
	dm_alloc_map a;
	int rc = dm_alloc_recognize(&m, NULL, &a, &err);
	CHECK(rc == DM_OK, "emscripten layout rc %d", rc);
	CHECK(
		strcmp(a.family, "dlmalloc") == 0 && a.confidence >= 0.9,
		"emscripten layout family '%s' conf %.3f", a.family, a.confidence
	);
	check_ranges(&a, &want, "emscripten layout");
	census_checks(&a, &want, EM_LEN, "emscripten layout");
	dm_alloc_map_free(&a);
	dm_mem_free(&m);
}

static void census_checks(
	const dm_alloc_map* a, const planted* want, uint64_t span_end, const char* what
) {
	uint64_t live = 0, dead = 0;
	for (int i = 0; i < want->nb; i++) live += want->blocks[i][1] - want->blocks[i][0];
	for (int i = 0; i < want->n; i++) dead += want->ranges[i][1] - want->ranges[i][0];
	uint64_t a_max = want->nb ? want->blocks[want->nb - 1][1] : 0;
	CHECK(
		a->live_bytes == live, "%s: live_bytes %llu planted %llu", what,
		(unsigned long long) a->live_bytes, (unsigned long long) live
	);
	CHECK(
		a->dead_bytes == dead, "%s: dead_bytes %llu planted %llu", what,
		(unsigned long long) a->dead_bytes, (unsigned long long) dead
	);
	CHECK(
		a->meta_bytes == 8ull * (uint64_t) want->nb + 16ull * (uint64_t) want->nfree,
		"%s: meta_bytes %llu planted %llu", what, (unsigned long long) a->meta_bytes,
		(unsigned long long) (8ull * (uint64_t) want->nb + 16ull * (uint64_t) want->nfree)
	);
	CHECK(
		a->a_max == a_max, "%s: a_max %llu planted %llu", what, (unsigned long long) a->a_max,
		(unsigned long long) a_max
	);
	CHECK(
		a->trailing_free == span_end - a_max, "%s: trailing_free %llu", what,
		(unsigned long long) a->trailing_free
	);
	CHECK(
		a->top_bytes == span_end - want->last, "%s: top_bytes %llu planted %llu", what,
		(unsigned long long) a->top_bytes, (unsigned long long) (span_end - want->last)
	);
}

// the module's __stack_pointer (a mutable i32 global, initial value EM_SP) is the heap start
static const uint8_t em_module[] = {
	0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x05, 0x03, 0x01, 0x00,
	0x01, 0x06, 0x08, 0x01, 0x7f, 0x01, 0x41, 0x80, 0x80, 0x04, 0x0b,
};

static void build_em(dm_mem* m, planted* want) {
	dm_mem_init(m, EM_LEN);
	fill_bytes(m, 0, EM_SP, 1);
	put32(m, 0x2000, 0);
	put32(m, 0x2004, 35);
	put32(m, 0x2020, 0);
	put32(m, 0x2024, 35);
	build_dl(m, EM_SP, EM_LEN, -1, want);
}

static void test_module_heap_start(void) {
	dm_static* st = NULL;
	dm_error err = {0};
	CHECK(
		dm_static_analyze(em_module, sizeof em_module, &st, &err) == DM_OK && st, "analyze: %s",
		err.msg
	);
	uint64_t sp = 0;
	CHECK(
		st && dm_static_stack_pointer(st, &sp) == 1 && sp == EM_SP, "stack pointer %llu",
		(unsigned long long) sp
	);
	dm_mem m;
	planted want;
	build_em(&m, &want);
	dm_alloc_map a;
	int rc = dm_alloc_recognize(&m, st, &a, &err);
	CHECK(
		rc == DM_OK && strcmp(a.family, "dlmalloc") == 0 && a.confidence >= 0.9,
		"module start rc %d family '%s' conf %.3f", rc, a.family, a.confidence
	);
	CHECK(strcmp(a.mode, "inferred") == 0, "module start mode '%s'", a.mode);
	CHECK(
		a.heap_base_used == EM_SP, "module start heap_base_used %llu",
		(unsigned long long) a.heap_base_used
	);
	check_ranges(&a, &want, "module start");
	census_checks(&a, &want, EM_LEN, "module start");
	dm_alloc_map_free(&a);
	dm_mem_free(&m);
	dm_static_free(st);
}

// authoritative mode: a manifest's heap_base starts the chain, and each other key must agree with
// it
static void test_manifest_start(void) {
	dm_mem m;
	planted want;
	build_em(&m, &want);
	dm_alloc_hint h;
	memset(&h, 0, sizeof h);
	h.has_heap_base = 1;
	h.heap_base = EM_SP;
	dm_alloc_map a;
	dm_error err = {0};
	int rc = dm_alloc_recognize_hint(&m, NULL, &h, &a, &err);
	CHECK(
		rc == DM_OK && strcmp(a.family, "dlmalloc") == 0 && strcmp(a.mode, "authoritative") == 0,
		"manifest start rc %d family '%s' mode '%s'", rc, a.family, a.mode
	);
	check_ranges(&a, &want, "manifest start");
	census_checks(&a, &want, EM_LEN, "manifest start");
	dm_alloc_map_free(&a);

	h.has_brk = 1;
	h.brk = EM_LEN - 8;
	rc = dm_alloc_recognize_hint(&m, NULL, &h, &a, &err);
	CHECK(
		rc == DM_EREFUSE && strcmp(a.family, "none") == 0 && strstr(err.msg, "brk") != NULL,
		"manifest brk disagreement rc %d family '%s' msg '%s'", rc, a.family, err.msg
	);
	dm_alloc_map_free(&a);
	h.brk = EM_LEN;
	rc = dm_alloc_recognize_hint(&m, NULL, &h, &a, &err);
	CHECK(
		rc == DM_OK && strcmp(a.family, "dlmalloc") == 0,
		"manifest brk agreement rc %d family '%s'", rc, a.family
	);
	dm_alloc_map_free(&a);
	h.has_brk = 0;

	h.has_stack = 1;
	h.stack_lo = 0x1000;
	h.stack_hi = EM_SP + 1;
	rc = dm_alloc_recognize_hint(&m, NULL, &h, &a, &err);
	CHECK(rc == DM_EREFUSE, "heap_base inside the stack gave rc %d", rc);
	h.has_stack = 0;

	h.heap_base = EM_SP + 8;
	rc = dm_alloc_recognize_hint(&m, NULL, &h, &a, &err);
	CHECK(
		rc == DM_EREFUSE && strcmp(a.family, "none") == 0, "heap_base off the chain gave rc %d", rc
	);
	h.heap_base = EM_SP;

	h.has_mstate = 1;
	h.mstate = EM_LEN + 100;
	rc = dm_alloc_recognize_hint(&m, NULL, &h, &a, &err);
	CHECK(rc == DM_EREFUSE, "mstate past the chain gave rc %d", rc);
	// emscripten's static malloc state sits below the stack and the heap: accepted
	h.mstate = 0x800;
	rc = dm_alloc_recognize_hint(&m, NULL, &h, &a, &err);
	CHECK(rc == DM_OK && strcmp(a.family, "dlmalloc") == 0, "static mstate gave rc %d", rc);
	dm_alloc_map_free(&a);
	// inside the stack: refused
	h.has_stack = 1;
	h.stack_lo = 0x400;
	h.stack_hi = EM_SP;
	rc = dm_alloc_recognize_hint(&m, NULL, &h, &a, &err);
	CHECK(rc == DM_EREFUSE, "mstate inside the stack gave rc %d", rc);
	h.has_stack = 0;
	h.has_mstate = 0;

	h.has_align = 1;
	h.malloc_alignment = 1024;
	rc = dm_alloc_recognize_hint(&m, NULL, &h, &a, &err);
	CHECK(rc == DM_EREFUSE, "alignment 1024 gave rc %d", rc);
	h.malloc_alignment = 8;
	rc = dm_alloc_recognize_hint(&m, NULL, &h, &a, &err);
	CHECK(rc == DM_OK && strcmp(a.family, "dlmalloc") == 0, "alignment 8 gave rc %d", rc);
	dm_alloc_map_free(&a);
	dm_mem_free(&m);
}

static long max_rss_mb(void) {
	struct rusage ru;
	getrusage(RUSAGE_SELF, &ru);
#ifdef __APPLE__
	return ru.ru_maxrss >> 20;
#else
	return ru.ru_maxrss >> 10;
#endif
}

// fuzz finding: a coredump declaring 4 GiB made the recognizer allocate the full size per call
static void test_sparse_4g(void) {
	const uint64_t big = 4ull << 30;
	long before = max_rss_mb();
	dm_error err = {0};

	dm_mem m;
	CHECK(dm_mem_init(&m, big) == DM_OK, "4 GiB init");
	planted want;
	build_tinyimg(&m, -1, &want);
	dm_alloc_map a;
	int rc = dm_alloc_recognize(&m, NULL, &a, &err);
	CHECK(
		rc == DM_OK && strcmp(a.family, "tinyimg-list") == 0, "4 GiB tinyimg rc %d family '%s'", rc,
		a.family
	);
	check_ranges(&a, &want, "4 GiB tinyimg");
	dm_alloc_map_free(&a);
	dm_mem_free(&m);

	dm_mem d;
	CHECK(dm_mem_init(&d, big) == DM_OK, "4 GiB init");
	planted dw;
	build_dl(&d, 0x200, 48 * 1024, -1, &dw);
	dm_alloc_map b;
	rc = dm_alloc_recognize(&d, NULL, &b, &err);
	CHECK(
		rc == DM_OK && strcmp(b.family, "dlmalloc") == 0, "4 GiB dlmalloc rc %d family '%s'", rc,
		b.family
	);
	check_ranges(&b, &dw, "4 GiB dlmalloc");
	dm_alloc_map_free(&b);
	dm_mem_free(&d);

	// one junk page far from the start: no chain, and the scans must not walk the zero pages
	dm_mem j;
	CHECK(dm_mem_init(&j, big) == DM_OK, "4 GiB init");
	fill_bytes(&j, 2ull << 30, (2ull << 30) + DM_PAGE, 1);
	dm_alloc_map c;
	rc = dm_alloc_recognize(&j, NULL, &c, &err);
	CHECK(rc == DM_OK && strcmp(c.family, "none") == 0, "4 GiB junk page family '%s'", c.family);
	dm_alloc_map_free(&c);
	dm_mem_free(&j);

	long grew = max_rss_mb() - before;
	CHECK(grew < 256, "4 GiB sparse recognition grew max RSS by %ld MB", grew);
}

int main(void) {
	test_tinyimg();
	test_dlmalloc();
	test_emscripten_stack();
	test_module_heap_start();
	test_manifest_start();
	test_sparse_4g();
	printf("test_alloc: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
