#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/research/p4fields.c"

static int checks = 0, failures = 0;

#define CHECK(cond, ...)                                                                           \
	do {                                                                                           \
		checks++;                                                                                  \
		if (!(cond)) {                                                                             \
			failures++;                                                                            \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                   \
			fprintf(stderr, __VA_ARGS__);                                                          \
			fprintf(stderr, "\n");                                                                 \
		}                                                                                          \
	} while (0)

static void put(dm_mem* m, uint64_t off, const void* src, size_t n) {
	const uint8_t* s = src;
	for (size_t i = 0; i < n; i++) {
		uint64_t o = off + i;
		dm_mem_page_rw(m, (uint32_t) (o / DM_PAGE))[o % DM_PAGE] = s[i];
	}
}

static void put_u(dm_mem* m, uint64_t off, uint64_t v, int n) {
	uint8_t b[8];
	for (int i = 0; i < n; i++) b[i] = (uint8_t) (v >> (8 * i));
	put(m, off, b, (size_t) n);
}

// mixed table at 0x2000 with 8 slots and buckets at 0x3100: int keys 1, 17 and 9
static void put_mixed3(dm_mem* m, uint64_t d) {
	put_u(m, 0x2000 + P4_REF_REFCOUNT, 1, 4);
	put_u(m, 0x2000 + P4_REF_TYPE_INFO, 7, 4);
	put_u(m, 0x2000 + P4_ARR_FLAGS, 0, 4);
	put_u(m, 0x2000 + P4_ARR_MASK, 0xfffffff0ULL, 4);
	put_u(m, 0x2000 + P4_ARR_DATA, d, 4);
	put_u(m, 0x2000 + P4_ARR_NUSED, 3, 4);
	put_u(m, 0x2000 + P4_ARR_NELEM, 3, 4);
	put_u(m, 0x2000 + P4_ARR_TSIZE, 8, 4);
	put_u(m, 0x2000 + P4_ARR_NEXTFREE, 18, 8);
	const uint64_t keys[3] = {1, 17, 9};
	const uint64_t next[3] = {0xffffffffULL, 0, 0xffffffffULL};
	for (int i = 0; i < 3; i++) {
		uint64_t e = d + (uint64_t) i * P4_BKT_SIZE;
		put_u(m, e + P4_ZVAL_TYPE, 4, 1);
		put_u(m, e + P4_ZVAL_NEXT, next[i], 4);
		put_u(m, e + P4_BKT_H, keys[i], 8);
	}
	for (int k = 0; k < 16; k++) {
		uint64_t v = k == 1 ? 32 : k == 9 ? 64 : 0xffffffffULL;
		put_u(m, d - 64 + 4 * (uint64_t) k, v, 4);
	}
}

// packed table at 0x6000 with two int zvals at 0x6100
static void put_packed2(dm_mem* m) {
	put_u(m, 0x6000 + P4_REF_REFCOUNT, 1, 4);
	put_u(m, 0x6000 + P4_REF_TYPE_INFO, 7, 4);
	put_u(m, 0x6000 + P4_ARR_FLAGS, P4_HASH_PACKED, 4);
	put_u(m, 0x6000 + P4_ARR_MASK, P4_HT_MIN_MASK, 4);
	put_u(m, 0x6000 + P4_ARR_DATA, 0x6100, 4);
	put_u(m, 0x6000 + P4_ARR_NUSED, 2, 4);
	put_u(m, 0x6000 + P4_ARR_NELEM, 2, 4);
	put_u(m, 0x6000 + P4_ARR_TSIZE, 8, 4);
	put_u(m, 0x6000 + P4_ARR_NEXTFREE, 2, 8);
	for (int i = 0; i < 2; i++) put_u(m, 0x6100 + 16 * (uint64_t) i + P4_ZVAL_TYPE, 4, 1);
}

// 200 strings from 0x4000, half of them hashed, all with refcount 1; a dead string at 0x9000
static void build_heap(dm_mem* m, p4_img* I, live_t* L, uint64_t (*blk)[2]) {
	dm_mem_init(m, 0x10000);
	memset(I, 0, sizeof *I);
	I->m = m;
	I->size = m->size;
	I->base = 0x1000;
	I->signed_char = 1;
	I->cls = calloc(m->size, 1);
	put_mixed3(m, 0x3100);
	put_packed2(m);
	uint64_t p = 0x4000;
	uint32_t seed = 7;
	for (int i = 0; i < 200; i++) {
		seed = seed * 1103515245u + 12345u;
		uint64_t n = 3 + (seed >> 16) % 10;
		uint8_t s[16];
		for (uint64_t k = 0; k < n; k++) {
			seed = seed * 1103515245u + 12345u;
			s[k] = (uint8_t) ('a' + (seed >> 16) % 26);
		}
		uint64_t h = i % 2 ? dm_p4_str_hash(s, n, 1) : 0;
		put_u(m, p + P4_REF_REFCOUNT, 1, 4);
		put_u(m, p + P4_REF_TYPE_INFO, 0x16, 4);
		put_u(m, p + P4_STR_H, h, 8);
		put_u(m, p + P4_STR_LEN, n, 4);
		put(m, p + P4_STR_VAL, s, n);
		p += (P4_STR_VAL + n + 1 + 7) & ~7ULL;
	}
	// a valid string outside every live block: the live-only walk must not see it
	put_u(m, 0x9000 + P4_REF_REFCOUNT, 1, 4);
	put_u(m, 0x9000 + P4_REF_TYPE_INFO, 0x16, 4);
	put_u(m, 0x9000 + P4_STR_LEN, 3, 4);
	put(m, 0x9000 + P4_STR_VAL, "dead", 3);
	blk[0][0] = 0x2000;
	blk[0][1] = 0x8000;
	L->b = blk;
	L->n = 1;
}

// 40-byte records with a shared tag and a few varying bytes
static void records(bytes* b, uint32_t seed, size_t n) {
	for (size_t i = 0; i < n; i++) {
		uint8_t r[40];
		memset(r, 0, sizeof r);
		memcpy(r, "zend_string_tag_v1", 18);
		seed = seed * 1103515245u + 12345u;
		r[24] = (uint8_t) seed;
		r[25] = (uint8_t) (seed >> 8);
		r[32] = (uint8_t) i;
		app(b, r, sizeof r);
	}
}

// a dictionary trained on one run of records shrinks a short held-out run of another
static void test_dict_stream(ZSTD_CCtx* cc) {
	bytes tr = {0}, held = {0}, samp = {0};
	size_t cnt = 0;
	uint8_t* d = NULL;
	size_t dn = 0;
	records(&tr, 1, 400);
	records(&held, 99, 12);
	CHECK(!take(&samp, &cnt, tr.p, tr.n, DZ_CHUNK, 256), "training samples are taken");
	CHECK(
		!train_one(&samp, cnt, DZ_CHUNK, &d, &dn) && dn > 0, "a dictionary trains (%zu bytes)", dn
	);
	strm plain = {.raw = held}, withd = {.raw = held, .dict = d, .dn = dn};
	CHECK(!zpack(cc, &plain) && !zpack(cc, &withd), "held-out stream packs with and without it");
	CHECK(
		withd.zn < plain.zn, "dictionary shrinks the held-out stream (%zu < %zu bytes)", withd.zn,
		plain.zn
	);
	CHECK(
		!zcheck(&withd) && withd.dec && !memcmp(withd.dec, held.p, held.n),
		"dictionary stream decodes byte-exact"
	);
	free(plain.z);
	free(withd.z);
	free(withd.dec);
	free(d);
	free(samp.p);
	free(tr.p);
	free(held.p);
}

// the full path: train on one heap, then analyze a second with the dictionaries
static void test_dict_analyze(void) {
	dm_mem mt, mh;
	p4_img It, Ih;
	uint64_t blkt[1][2], blkh[1][2];
	live_t Lt, Lh;
	build_heap(&mt, &It, &Lt, blkt);
	build_heap(&mh, &Ih, &Lh, blkh);
	dctx X;
	memset(&X, 0, sizeof X);
	X.train = 1;
	fres Rt;
	memset(&Rt, 0, sizeof Rt);
	CHECK(!analyze(&It, &Lt, &Rt, &X), "training pass runs");
	X.train = 0;
	CHECK(!dict_train_all(&X), "dictionaries train from the training pass");
	fres R;
	memset(&R, 0, sizeof R);
	CHECK(
		!analyze(&Ih, &Lh, &R, &X) && R.roundtrip && R.accounting,
		"analysis with dictionaries returns the live bytes byte-exact"
	);
	dctx_free(&X);
	free(It.cls);
	free(Ih.cls);
	dm_mem_free(&mt);
	dm_mem_free(&mh);
}

int main(void) {
	dm_mem m;
	p4_img I;
	uint64_t blk[1][2];
	live_t L;
	build_heap(&m, &I, &L, blk);
	fres R;
	memset(&R, 0, sizeof R);
	int rc = analyze(&I, &L, &R, NULL);
	CHECK(rc == 0, "analysis runs");
	CHECK(R.roundtrip, "live bytes come back byte-exact from the field streams and the metadata");
	CHECK(R.accounting, "class and field bytes add up to the live bytes");
	CHECK(
		R.live == 0x6000, "live bytes are the block payloads (%llu)", (unsigned long long) R.live
	);
	CHECK(
		R.nobj[F_STR] == 200, "200 live strings, the dead one is excluded (%llu)",
		(unsigned long long) R.nobj[F_STR]
	);
	CHECK(
		R.nobj[F_ARR] == 2 && R.nobj[F_BKT] == 1 && R.nobj[F_ZV] == 1,
		"two tables headers, one mixed bucket block, one packed zval block"
	);
	CHECK(R.nobj[F_HASH] == 2, "two hash index objects");
	CHECK(R.cls_raw[F_BKT] == 256 && R.cls_raw[F_ZV] == 128, "bucket and zval bytes");
	CHECK(
		R.str_hashed == 100 && R.str_match == 100,
		"stored string hashes all rebuild from content (%llu of %llu)",
		(unsigned long long) R.str_match, (unsigned long long) R.str_hashed
	);
	CHECK(R.slots == 16 && R.slots_exact == 16, "the mixed table's slots rebuild exactly");
	CHECK(
		R.fld_z[0] * 4 < R.cls_ao_z[F_STR],
		"identical refcounts (%llu bytes coded) far below their address-order form (%llu)",
		(unsigned long long) R.fld_z[0], (unsigned long long) R.cls_ao_z[F_STR]
	);
	CHECK(R.om_raw >= 3 * (200 + 4), "object metadata holds one record per object");
	uint64_t fz = 0;
	for (int f = 0; f < NFD; f++) fz += R.fld_z[f];
	CHECK(
		R.transposed == fz + R.res_z + R.om_z + R.bm_z,
		"transposed total is the sum of its streams and metadata"
	);
	uint64_t nobj = 0;
	for (int c = 0; c < F_NC; c++) nobj += R.nobj[c];
	CHECK(
		R.desc_raw == nobj && R.omf_raw == 9 * nobj,
		"one descriptor byte and one 9-byte fixed record per object (%llu objects)",
		(unsigned long long) nobj
	);
	CHECK(R.payload_z == fz, "payload component is the field streams");
	CHECK(
		R.a4_total == fz + R.res_z + R.omf_z + R.bmf_z,
		"fixed-width total is payload, residue and fixed-width metadata"
	);
	CHECK(R.bmf_raw == 8 * L.n, "one 8-byte fixed record per live block");
	CHECK(
		R.res_ldm_ok && R.res_ldm_z > 0,
		"residue under the baseline coder decodes byte-exact (%llu bytes)",
		(unsigned long long) R.res_ldm_z
	);
	CHECK(
		R.a5_total == fz + R.res_ldm_z + R.om_z + R.bm_z,
		"A5 total is payload, residue under the baseline coder and metadata"
	);
	CHECK(R.b1 > 0 && R.b2 > 0, "baselines measured");
	free(I.cls);
	dm_mem_free(&m);

	ZSTD_CCtx* cc = ZSTD_createCCtx();
	test_dict_stream(cc);
	ZSTD_freeCCtx(cc);
	test_dict_analyze();
	uint8_t rep[4096];
	for (size_t i = 0; i < sizeof rep; i++) rep[i] = (uint8_t) (i % 37);
	uint64_t zl = 0, zd = 0;
	CHECK(
		!ldm_code(rep, sizeof rep, NULL, 0, &zl) && zl > 0 && zl * 10 < sizeof rep,
		"repeated bytes code far below raw under the baseline coder (%llu)", (unsigned long long) zl
	);
	CHECK(
		!ldm_code(rep, sizeof rep, rep, 1024, &zd) && zd > 0,
		"the baseline coder with a dictionary round-trips"
	);
	char buf[256];
	CHECK(
		!strcmp(chain_of("x/drupal-admin/0001.mem", buf, sizeof buf), "drupal-admin"),
		"the chain of an image is its directory name"
	);
	CHECK(
		!strcmp(chain_of("0001.mem", buf, sizeof buf), "."),
		"an image with no directory is chain '.'"
	);
	printf("test_p4fields: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
