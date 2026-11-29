#include "../../src/research/p4prov.c"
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

static void put32(uint8_t* p, uint32_t v) {
	p[0] = (uint8_t) v;
	p[1] = (uint8_t) (v >> 8);
	p[2] = (uint8_t) (v >> 16);
	p[3] = (uint8_t) (v >> 24);
}

static uint8_t a0[8000], a1[6000], a2[300], a3[300];

// art 0 and 1 are pack-like, 2 is planted whole in the heap, 3 only 299 bytes of it are
static void build(dm_p4_corpus* c) {
	fill(a0, sizeof a0, 0);
	fill(a1, sizeof a1, 0);
	fill(a2, sizeof a2, 0);
	fill(a3, sizeof a3, 0);
	CHECK(!dm_p4_corpus_add(c, "a0", a0, sizeof a0));
	CHECK(!dm_p4_corpus_add(c, "a1", a1, sizeof a1));
	CHECK(!dm_p4_corpus_add(c, "a2", a2, sizeof a2));
	CHECK(!dm_p4_corpus_add(c, "a3", a3, sizeof a3));
	CHECK(!dm_p4_corpus_index(c));
}

static void test_g1(void) {
	dm_p4_corpus c = {0};
	build(&c);
	uint8_t img[40000];
	fill(img, sizeof img, 128);
	memcpy(img + 1000, a0 + 100, 64); // whole allocation of art 0
	memcpy(img + 2000, a0 + 300, 64); // one byte differs: no full copy
	img[2030] ^= 0x40;
	memcpy(img + 3000, a0 + 500, 15); // below the 16-byte minimum
	pv_blk b[3] = {{1000, 1064, K_NONE}, {2000, 2064, K_NONE}, {3000, 3015, K_NONE}};
	pv_hit h[3];
	uint64_t cap = 0;
	pv_g1(&c, img, b, 3, h, &cap);
	CHECK(h[0].hit == 1 && h[0].art == 0 && h[0].off == 100);
	CHECK(h[1].hit == 0);
	CHECK(h[2].hit == 0);
	dm_p4_corpus_free(&c);
}

static void test_g2(void) {
	dm_p4_corpus c = {0};
	build(&c);
	uint8_t img[12000];
	fill(img, sizeof img, 128);
	// x and y are address-adjacent: an 8-byte header between them is also a copy of art 1
	memcpy(img + 5000, a1 + 1000, 48);
	memcpy(img + 5048, a1 + 1048, 8);
	memcpy(img + 5056, a1 + 1056, 48);
	// z sits 24 bytes after y: too far for one run
	memcpy(img + 5128, a1 + 1128, 48);
	// w and v are at a constant delta, but the gap between them differs from art 1
	memcpy(img + 6000, a1 + 2000, 48);
	memcpy(img + 6056, a1 + 2056, 48);
	pv_blk b[5] = {
		{5000, 5048, K_NONE},
		{5056, 5104, K_NONE},
		{5128, 5176, K_NONE},
		{6000, 6048, K_NONE},
		{6056, 6104, K_NONE}
	};
	pv_hit h[5];
	uint64_t cap = 0;
	pv_g1(&c, img, b, 5, h, &cap);
	for (int i = 0; i < 5; i++) CHECK(h[i].hit == 1);
	pv_spans s = {0};
	pv_g2(&c, img, b, h, 5, &s);
	// x+y, then z, then w and v apart
	CHECK(s.n == 4);
	CHECK(s.n >= 1 && s.s[0].pos == 5000 && s.s[0].len == 104 && s.s[0].off == 1000);
	dm_p4_corpus_free(&c);
	free(s.s);
}

static void test_g3(void) {
	dm_p4_corpus c = {0};
	build(&c);
	uint8_t img[12000];
	fill(img, sizeof img, 128);
	memcpy(img + 7000, a2, sizeof a2);
	memcpy(img + 9000, a3, sizeof a3 - 1);
	// the image is the held side; art 2 and 3 are the artifacts looked for
	pv_spans s = {0};
	pv_g3(&c, 2, 4, img, sizeof img, &s);
	CHECK(s.n == 1);
	CHECK(s.n == 1 && s.s[0].pos == 7000 && s.s[0].len == 300 && s.s[0].art == 2);
	dm_p4_corpus_free(&c);
	free(s.s);
}

static void test_g4(void) {
	// same class object, heap pointers shifted by the object's own delta
	static uint8_t tr[20000], hd[20000];
	fill(tr, sizeof tr, 128);
	fill(hd, sizeof hd, 128);
	const uint32_t lo = 4096, hi = 20000;
	for (int k = 0; k < 8; k++) put32(tr + 8000 + 4 * k, 0xabcdef00u + k);
	put32(tr + 8000, 66); // below the heap range, so it is not a pointer
	put32(tr + 8004, 9000);
	put32(tr + 8008, 0x55);
	put32(tr + 8012, 12000);
	dm_p4_corpus c = {0};
	CHECK(!dm_p4_corpus_add(&c, "t0", tr, sizeof tr));
	CHECK(!dm_p4_corpus_index(&c));
	pv_blk tb[1] = {{8000, 8032, K_CLASS}};
	pv_obj* to = NULL;
	size_t nto = 0, capto = 0;
	CHECK(!pv_objs(0, tr, sizeof tr, tb, 1, lo, hi, &to, &nto, &capto));
	pv_sort_objs(to, nto);
	CHECK(nto == 1);

	// the object at 10000 has delta 2000 and both heap pointers moved by 2000
	for (int k = 0; k < 8; k++) put32(hd + 10000 + 4 * k, 0xabcdef00u + k);
	put32(hd + 10000, 66);
	put32(hd + 10004, 11000);
	put32(hd + 10008, 0x55);
	put32(hd + 10012, 14000);
	// the object at 15000 has delta 7000 but its second pointer moved by 7004
	for (int k = 0; k < 8; k++) put32(hd + 15000 + 4 * k, 0xabcdef00u + k);
	put32(hd + 15000, 66);
	put32(hd + 15004, 16000);
	put32(hd + 15008, 0x55);
	put32(hd + 15012, 19004);
	pv_blk hb[2] = {{10000, 10032, K_CLASS}, {15000, 15032, K_CLASS}};
	pv_spans s = {0};
	size_t mism = 0;
	uint32_t gart[1] = {0};
	CHECK(!pv_g4(&c, hd, sizeof hd, lo, hi, hb, 2, to, nto, gart, &s, &mism));
	CHECK(s.n == 1);
	CHECK(s.n == 1 && s.s[0].pos == 10000 && s.s[0].len == 32 && s.s[0].off == 8000);
	CHECK(s.n == 1 && s.s[0].rebase && s.s[0].delta == 2000);
	CHECK(mism == 1);
	// an excluded train image is not a candidate: no span and no mismatch
	uint32_t gone[1] = {UINT32_MAX};
	pv_spans s2 = {0};
	size_t mism2 = 0;
	CHECK(!pv_g4(&c, hd, sizeof hd, lo, hi, hb, 2, to, nto, gone, &s2, &mism2));
	CHECK(s2.n == 0 && mism2 == 0);
	dm_p4_corpus_free(&c);
	free(to);
	free(s.s);
	free(s2.s);
}

static void test_keep(void) {
	const char* held = "/w/captures/drupal-warm-admin/0000-r1-login.mem";
	CHECK(pv_keep(PV_KEEP_ALL, held, "/w/captures/drupal-warm-admin/0005-r2-login.mem"));
	// the same capture directory goes in both exclusion modes
	CHECK(!pv_keep(PV_KEEP_OTHER_CHAIN, held, "/w/captures/drupal-warm-admin/0005-r2-login.mem"));
	CHECK(!pv_keep(PV_KEEP_OTHER_CLASS, held, "/w/captures/drupal-warm-admin/0005-r2-login.mem"));
	// another directory is kept, unless it shares the leading route word (warm)
	const char* bust = "/w/captures/drupal-warm-bust/0004-r2-warm-bust-1.mem";
	CHECK(pv_keep(PV_KEEP_OTHER_CHAIN, held, bust));
	CHECK(!pv_keep(PV_KEEP_OTHER_CLASS, held, bust));
	CHECK(pv_keep(PV_KEEP_OTHER_CLASS, held, "/w/captures/drupal-admin/0007-r2-login.mem"));
}

static void test_cost(void) {
	dm_p4_corpus c = {0};
	build(&c);
	uint8_t img[40000];
	fill(img, sizeof img, 128);
	memcpy(img + 100, a0 + 100, 64);
	pv_blk b[1] = {{100, 164, K_NONE}};
	pv_spans s = {0};
	pv_push(&s, (pv_span){.pos = 100, .len = 64, .art = 0, .off = 100});
	pv_arm r;
	CHECK(!pv_cost(&c, img, sizeof img, &s, b, 1, &r));
	// identity: count 1, length 2, "a0"; records: count 1, gap 100, index 0, off 100, len 64,
	// transform
	CHECK(r.refs_raw == 10);
	CHECK(r.covered == 64 && r.covered_live == 64);
	CHECK(r.nspan == 1);
	// a span whose bytes are not the artifact's must not be costed
	pv_spans bad = {0};
	pv_push(&bad, (pv_span){.pos = 200, .len = 64, .art = 0, .off = 100});
	pv_arm rb;
	CHECK(pv_cost(&c, img, sizeof img, &bad, b, 1, &rb) != 0);
	free(bad.s);
	free(s.s);
	dm_p4_corpus_free(&c);
}

int main(void) {
	test_g1();
	test_g2();
	test_g3();
	test_g4();
	test_keep();
	test_cost();
	return t_done("test_p4prov");
}
