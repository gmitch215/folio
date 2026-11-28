#include "../../src/research/p4pack.h"
#include "core_test.h"

// pack bytes are below 128 and heap filler is at least 128, so no filler byte extends a copy
static uint32_t xs = 2463534242u;

static uint8_t next_byte(uint8_t base) {
	xs ^= xs << 13;
	xs ^= xs >> 17;
	xs ^= xs << 5;
	return (uint8_t) (base + xs % 128);
}

static void fill(uint8_t* p, size_t n, uint8_t base) {
	for (size_t i = 0; i < n; i++) p[i] = next_byte(base);
}

static uint8_t pk0[3000], pk1[5000], pk2[9000];

static void build_corpus(dm_p4_corpus* c) {
	fill(pk0, sizeof pk0, 0);
	fill(pk1, sizeof pk1, 0);
	fill(pk2, sizeof pk2, 0);
	CHECK(!dm_p4_corpus_add(c, "a0", pk0, sizeof pk0));
	CHECK(!dm_p4_corpus_add(c, "a1", pk1, sizeof pk1));
	CHECK(!dm_p4_corpus_add(c, "a2", pk2, sizeof pk2));
	CHECK(!dm_p4_corpus_index(c));
}

static void test_planted(void) {
	dm_p4_corpus c = {0};
	build_corpus(&c);
	uint8_t heap[40000];
	fill(heap, sizeof heap, 128);
	memcpy(heap + 1000, pk1 + 100, 16);
	memcpy(heap + 5000, pk0 + 2900, 100); // ends exactly at the artifact's last byte
	memcpy(heap + 20000, pk2 + 4000, 4096);
	memcpy(heap + 39984, pk1 + 4984, 16); // ends at the image's last byte
	dm_p4_matches ms = {0};
	CHECK(!dm_p4_scan(&c, heap, sizeof heap, &ms));
	CHECK(ms.n == 4);
	const dm_p4_match want[4] = {
		{1, 100, 16, 1000}, {0, 2900, 100, 5000}, {2, 4000, 4096, 20000}, {1, 4984, 16, 39984}
	};
	if (ms.n == 4) {
		uint64_t covered = 0;
		for (int i = 0; i < 4; i++) {
			CHECK(ms.m[i].art == want[i].art);
			CHECK(ms.m[i].off == want[i].off);
			CHECK(ms.m[i].len == want[i].len);
			CHECK(ms.m[i].pos == want[i].pos);
			covered += ms.m[i].len;
		}
		CHECK(covered == 16 + 100 + 4096 + 16);
	}
	CHECK(ms.cap_hits == 0);
	dm_p4_matches_free(&ms);
	dm_p4_corpus_free(&c);
}

static void test_threshold_and_boundary(void) {
	dm_p4_corpus c = {0};
	build_corpus(&c);
	uint8_t heap[2048];
	fill(heap, sizeof heap, 128);
	memcpy(heap + 100, pk1 + 100, 15);
	dm_p4_matches ms = {0};
	CHECK(!dm_p4_scan(&c, heap, sizeof heap, &ms));
	CHECK(ms.n == 0);
	memcpy(heap + 100, pk1 + 100, 16);
	CHECK(!dm_p4_scan(&c, heap, sizeof heap, &ms));
	CHECK(ms.n == 1 && ms.m[0].len == 16 && ms.m[0].off == 100);
	dm_p4_matches_free(&ms);

	// 8 bytes from the end of a0 followed by 8 from the start of a1: no window lies in one artifact
	fill(heap, sizeof heap, 128);
	memcpy(heap + 100, pk0 + 2992, 8);
	memcpy(heap + 108, pk1, 8);
	CHECK(!dm_p4_scan(&c, heap, sizeof heap, &ms));
	CHECK(ms.n == 0);
	dm_p4_matches_free(&ms);

	CHECK(!dm_p4_scan(&c, heap, 10, &ms));
	CHECK(ms.n == 0);
	dm_p4_matches_free(&ms);
	dm_p4_corpus_free(&c);
}

// a run of one byte is in both the pack and the heap; it must not count as a copy
static void test_uniform(void) {
	static uint8_t z[200];
	fill(z, sizeof z, 0);
	memset(z + 50, 0, 100);
	dm_p4_corpus c = {0};
	CHECK(!dm_p4_corpus_add(&c, "z", z, sizeof z));
	CHECK(!dm_p4_corpus_index(&c));
	uint8_t heap[300];
	fill(heap, sizeof heap, 128);
	memset(heap + 10, 0, 80);
	dm_p4_matches ms = {0};
	CHECK(!dm_p4_scan(&c, heap, sizeof heap, &ms));
	CHECK(ms.n == 0);
	dm_p4_matches_free(&ms);
	dm_p4_corpus_free(&c);
}

static void test_cost(void) {
	CHECK(dm_p4_ref_bytes(3, 300, 16) == 1 + 2 + 1 + 1);
	CHECK(dm_p4_ref_bytes(200, 70000, 300) == 2 + 3 + 2 + 1);
	CHECK(dm_p4_ref_bytes(0, 0, 16) == 4);
}

int main(void) {
	test_planted();
	test_threshold_and_boundary();
	test_uniform();
	test_cost();
	return t_done("test_p4pack");
}
