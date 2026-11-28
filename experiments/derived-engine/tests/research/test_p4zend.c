#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/research/p4zend.c"

static int checks = 0, failures = 0;

static int arr_at(const p4_img* I, uint64_t p, p4_arr* a) {
	return arr_check(I, p, a) == A_OK;
}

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

// an image whose heap starts at 0x1000; the 0x800 page is static data
static void img_init(p4_img* I, dm_mem* m, uint64_t size) {
	dm_mem_init(m, size);
	memset(I, 0, sizeof *I);
	I->m = m;
	I->size = m->size;
	I->base = 0x1000;
	I->signed_char = 1;
	I->cls = calloc(m->size, 1);
}

// php-src zend_inline_hash_func, compiled verbatim on x86-64 and with the unrolled branch
static void test_hash(void) {
	static const struct {
		const char* s;
		size_t n;
		uint64_t h;
	} v[] = {
		{"", 0, 0x8000000000001505ULL},
		{"a", 1, 0x800000000002b606ULL},
		{"abc", 3, 0x800000000b885c8bULL},
		{"Drupal", 6, 0x80000652aececaadULL},
		{"node_field_data", 15, 0xcd9baac144386c47ULL},
		{"0123456789abcdefghijklmnopqrstuvwxyz", 36, 0xbad310431acb2591ULL},
		{"\xe9", 1, 0x800000000002b58eULL},
		{"caf\xc3\xa9 au lait", 13, 0xbfdc1a7d078ac5fbULL},
		{"\xff\x80\x7f", 3, 0x800000000b869ea3ULL},
		{"12345678", 8, 0x801ae4e937eef629ULL},
		{"1234567", 7, 0x8000d0a237ff7bd1ULL},
	};
	for (size_t i = 0; i < sizeof v / sizeof v[0]; i++)
		CHECK(
			dm_p4_str_hash((const uint8_t*) v[i].s, v[i].n, 1) == v[i].h, "signed hash vector %zu",
			i
		);
	CHECK(
		dm_p4_str_hash((const uint8_t*) "\xe9", 1, 0) == 0x800000000002b68eULL,
		"unsigned hash of a high byte"
	);
	CHECK(
		dm_p4_str_hash((const uint8_t*) "\xff\x80\x7f", 3, 0) == 0x800000000b8b00a3ULL,
		"unsigned hash of high bytes"
	);
}

// a zend_string "abc" at p with the given refcount, type_info, h and terminator byte
static void put_abc(dm_mem* m, uint64_t p, uint64_t rc, uint64_t ti, uint64_t h, uint8_t nul) {
	put_u(m, p + P4_REF_REFCOUNT, rc, 4);
	put_u(m, p + P4_REF_TYPE_INFO, ti, 4);
	put_u(m, p + P4_STR_H, h, 8);
	put_u(m, p + P4_STR_LEN, 3, 4);
	put(m, p + P4_STR_VAL, "abc", 3);
	put(m, p + P4_STR_VAL + 3, &nul, 1);
}

static void test_strings(void) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 1 << 20);
	const uint64_t good = 0x800000000b885c8bULL, p = 0x1000;
	uint64_t len = 0, h = 0;
	put_abc(&m, p, 1, 0x16, good, 0);
	CHECK(str_at(&I, p, &len, &h, NULL) && len == 3 && h == good, "valid hashed string");
	put_abc(&m, p, 1, 0x16, good + 1, 0);
	CHECK(!str_at(&I, p, &len, &h, NULL), "near miss: wrong hash");
	put_abc(&m, p, 1, 0x16, good & ~(1ULL << 63), 0);
	CHECK(!str_at(&I, p, &len, &h, NULL), "near miss: hash without the high bit");
	put_abc(&m, p, 1, 0x16, good, 'x');
	CHECK(!str_at(&I, p, &len, &h, NULL), "near miss: no NUL after val");
	put_abc(&m, p, 0, 0x16, good, 0);
	CHECK(!str_at(&I, p, &len, &h, NULL), "near miss: refcount 0");
	put_abc(&m, p, 1, 0x06, good, 0);
	CHECK(!str_at(&I, p, &len, &h, NULL), "near miss: IS_STRING without NOT_COLLECTABLE");
	put_abc(&m, p, 1, 0x16 | (1ULL << 10), good, 0);
	CHECK(!str_at(&I, p, &len, &h, NULL), "near miss: GC info bits set");
	put_abc(&m, p, 1, 0x16, 0, 0);
	CHECK(str_at(&I, p, &len, &h, NULL) && len == 3 && h == 0, "string with h not computed");
	free(I.cls);
	dm_mem_free(&m);
}

// mixed array at 0x2000 with 8 slots: int keys 1, 17 and 9 inserted in that order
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
	// slot 1 holds the newest chain head (17, byte offset 32); slot 9 holds 9 at byte offset 64
	for (int k = 0; k < 16; k++) {
		uint64_t v = k == 1 ? 32 : k == 9 ? 64 : 0xffffffffULL;
		put_u(m, d - 64 + 4 * (uint64_t) k, v, 4);
	}
}

static void test_mixed(void) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 1 << 20);
	const uint64_t d = 0x3100;
	put_mixed3(&m, d);
	p4_arr a;
	CHECK(arr_at(&I, 0x2000, &a) && a.kind == 2 && a.n == 8 && a.data == d, "mixed table accepted");
	put_u(&m, 0x2000 + P4_REF_TYPE_INFO, 7 | (3 << 10), 4);
	CHECK(arr_at(&I, 0x2000, &a) && a.kind == 2, "table in the gc root buffer is accepted");
	put_u(&m, 0x2000 + P4_REF_TYPE_INFO, 7, 4);
	rebuild_check(&I, &a, 3);
	CHECK(
		I.st.slots == 16 && I.st.slots_match == 16, "rebuilt hash slots match (%llu of %llu)",
		(unsigned long long) I.st.slots_match, (unsigned long long) I.st.slots
	);
	CHECK(I.st.next_links == 3 && I.st.next_match == 3, "chain links match");
	CHECK(I.st.mixed_exact == 1, "table is exact");

	memset(&I.st, 0, sizeof I.st);
	put_u(&m, d - 64 + 4 * 9, 0, 4);
	rebuild_check(&I, &a, 3);
	CHECK(I.st.slots_match == 15 && I.st.mixed_exact == 0, "one wrong slot is counted, not hidden");

	// near miss: nTableSize 12 is not a power of two
	put_u(&m, 0x2000 + P4_ARR_TSIZE, 12, 4);
	put_u(&m, 0x2000 + P4_ARR_MASK, 0xffffffe8ULL, 4);
	CHECK(!arr_at(&I, 0x2000, &a), "near miss: non-power-of-two size");
	put_u(&m, 0x2000 + P4_ARR_TSIZE, 8, 4);
	put_u(&m, 0x2000 + P4_ARR_MASK, 0xfffffff0ULL, 4);

	// near miss: the bucket's h is not the hash of its string key
	put_u(&m, 0x2000 + P4_ARR_NUSED, 1, 4);
	put_u(&m, 0x2000 + P4_ARR_NELEM, 1, 4);
	put_u(&m, d + P4_BKT_KEY, 0x4000, 4);
	put_abc(&m, 0x4000, 1, 0x16, 0x800000000b885c8bULL, 0);
	CHECK(!arr_at(&I, 0x2000, &a), "near miss: bucket h differs from its key's hash");
	put_u(&m, d + P4_BKT_H, 0x800000000b885c8bULL, 8);
	CHECK(arr_at(&I, 0x2000, &a) && a.kind == 2, "string key with the matching h is accepted");

	// near miss: nNumOfElements disagrees with the live buckets
	put_u(&m, 0x2000 + P4_ARR_NELEM, 2, 4);
	CHECK(!arr_at(&I, 0x2000, &a), "near miss: nNumOfElements");
	free(I.cls);
	dm_mem_free(&m);
}

static void test_packed_uninit(void) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 1 << 20);
	const uint64_t d = 0x5100;
	put_u(&m, 0x2400 + P4_REF_REFCOUNT, 1, 4);
	put_u(&m, 0x2400 + P4_REF_TYPE_INFO, 7, 4);
	put_u(&m, 0x2400 + P4_ARR_FLAGS, 4, 4);
	put_u(&m, 0x2400 + P4_ARR_MASK, 0xfffffffeULL, 4);
	put_u(&m, 0x2400 + P4_ARR_DATA, d, 4);
	put_u(&m, 0x2400 + P4_ARR_NUSED, 3, 4);
	put_u(&m, 0x2400 + P4_ARR_NELEM, 3, 4);
	put_u(&m, 0x2400 + P4_ARR_TSIZE, 8, 4);
	for (int i = 0; i < 3; i++) put_u(&m, d + 16 * (uint64_t) i + P4_ZVAL_TYPE, 4, 1);
	p4_arr a;
	CHECK(arr_at(&I, 0x2400, &a) && a.kind == 1, "packed table accepted");
	put_u(&m, d + 16 + P4_ZVAL_TYPE, 15, 1);
	CHECK(!arr_at(&I, 0x2400, &a), "near miss: a zval type above IS_ALIAS_PTR");
	put_u(&m, d + 16 + P4_ZVAL_TYPE, 4, 1);

	put_u(&m, 0x2800 + P4_REF_REFCOUNT, 1, 4);
	put_u(&m, 0x2800 + P4_REF_TYPE_INFO, 7, 4);
	put_u(&m, 0x2800 + P4_ARR_FLAGS, 8, 4);
	put_u(&m, 0x2800 + P4_ARR_MASK, 0xfffffffeULL, 4);
	put_u(&m, 0x2800 + P4_ARR_DATA, 0x800, 4);
	put_u(&m, 0x2800 + P4_ARR_TSIZE, 8, 4);
	CHECK(arr_at(&I, 0x2800, &a) && a.kind == 0, "uninitialized table with the static bucket");
	put_u(&m, 0x2800 + P4_ARR_DATA, 0x1800, 4);
	CHECK(!arr_at(&I, 0x2800, &a), "near miss: uninitialized table pointing into the heap");
	free(I.cls);
	dm_mem_free(&m);
}

// the census classes a string header, its payload and a mixed table's buckets and hash index
static void test_census(void) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 2 << 20);
	const uint64_t d = 0x3100;
	put_mixed3(&m, d);
	put_abc(&m, 0x1000, 1, 0x16, 0x800000000b885c8bULL, 0);
	put(&m, 0x1000 + (1 << 20) + 5, "\x01",
		1);                                    // unclaimed, in the second MiB above the data extent
	put_u(&m, 0x2c00 + P4_REF_REFCOUNT, 1, 4); // array shape, empty table size: a near miss
	put_u(&m, 0x2c00 + P4_REF_TYPE_INFO, 7, 4);
	put_abc(&m, 0x2e00, 1, 0x16, 0, 'x'); // string shape, no NUL: a near miss
	census(&I);
	CHECK(
		I.st.near_arr == 1 && I.st.near_str == 1, "shaped headers that fail count as near misses"
	);
	p4_row r;
	memset(&r, 0, sizeof r);
	account(&I, &r);
	CHECK(r.band[1] == 1, "unclaimed byte lands in its MiB band");
	CHECK(I.cls[0x1000] == K_STR_HEAD && I.cls[0x1013] == K_STR_HEAD, "string header bytes");
	CHECK(I.cls[0x1014] == K_STR_PAYLOAD && I.cls[0x1017] == K_STR_PAYLOAD, "string payload bytes");
	CHECK(I.cls[0x2000] == K_ARR_HEAD && I.cls[0x2037] == K_ARR_HEAD, "array header bytes");
	CHECK(I.cls[d - 64] == K_HASH && I.cls[d - 1] == K_HASH, "hash index bytes");
	CHECK(I.cls[d] == K_BUCKETS && I.cls[d + 32 * 8 - 1] == K_BUCKETS, "bucket bytes");
	CHECK(I.st.strings == 1 && I.st.mixed == 1, "one string and one table counted");
	free(I.cls);
	dm_mem_free(&m);
}

// the class table holds IS_ALIAS_PTR buckets (zend_API.c ZVAL_ALIAS_PTR); 15 is _IS_ERROR, never
// stored
static void test_alias_zval(void) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 1 << 20);
	const uint64_t d = 0x3100;
	put_mixed3(&m, d);
	p4_arr a;
	put_u(&m, d + P4_ZVAL_TYPE, 14, 1);
	CHECK(arr_at(&I, 0x2000, &a), "a bucket holding IS_ALIAS_PTR is accepted");
	put_u(&m, d + P4_ZVAL_TYPE, 15, 1);
	CHECK(!arr_at(&I, 0x2000, &a), "near miss: a bucket of type 15");
	free(I.cls);
	dm_mem_free(&m);
}

// zend_vm_opcodes.h: ZEND_ADD, ZEND_RECV, ZEND_DECLARE_LAMBDA_FUNCTION, ZEND_ECHO
#define OP_ADD 1
#define OP_RECV 63
#define OP_LAMBDA 142
#define OP_ECHO 136

static void put_op(dm_mem* m, uint64_t o, uint64_t lineno) {
	put_u(m, o + 20, lineno, 4);
	put_u(m, o + 24, OP_ECHO, 1);
	put_u(m, o + 25, 1, 1);
}

// ten zend_op records claim their 280 bytes; five do not reach OP_MIN_RUN; the control 2 bytes off
// the 4-byte grid finds nothing
static void test_ops(void) {
	dm_mem m;
	p4_img I, C;
	img_init(&I, &m, 1 << 20);
	I.reg = malloc(m.size);
	memset(I.reg, G_LIVE, m.size);
	const uint64_t run = 0x2000, shorter = 0x4000;
	for (uint64_t k = 0; k < 10; k++) put_op(&m, run + k * OP_SIZE, k + 1);
	for (uint64_t k = 0; k < 5; k++) put_op(&m, shorter + k * OP_SIZE, k + 1);
	uint64_t runs = 0, bytes = 0;
	ops_scan(&I, I.base, &runs, &bytes);
	CHECK(
		runs == 1 && bytes == 10 * OP_SIZE, "one run of ten records (runs %llu, bytes %llu)",
		(unsigned long long) runs, (unsigned long long) bytes
	);
	CHECK(
		I.cls[run] == K_OPS && I.cls[run + 10 * OP_SIZE - 1] == K_OPS,
		"the run's bytes are op arrays"
	);
	CHECK(I.cls[run + 10 * OP_SIZE] == K_NONE, "the byte after the run is not claimed");
	CHECK(I.cls[shorter] == K_NONE, "a run shorter than OP_MIN_RUN is not claimed");

	C = I;
	C.cls = calloc(m.size, 1);
	ops_scan(&C, I.base + 2, &runs, &bytes);
	CHECK(
		runs == 0 && bytes == 0, "control off the grid finds no runs (runs %llu)",
		(unsigned long long) runs
	);
	free(C.cls);
	free(I.reg);
	free(I.cls);
	dm_mem_free(&m);
}

// runs found in ten records of one opcode and operand types, all at line `line`
static uint64_t op_runs(uint64_t opc, uint64_t op1, uint64_t op2, uint64_t res, uint64_t line) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 1 << 20);
	I.reg = malloc(m.size);
	memset(I.reg, G_LIVE, m.size);
	for (uint64_t k = 0; k < 10; k++) {
		uint64_t o = I.base + k * OP_SIZE;
		put_u(&m, o + 20, line, 4);
		put_u(&m, o + 24, opc, 1);
		put_u(&m, o + 25, op1, 1);
		put_u(&m, o + 26, op2, 1);
		put_u(&m, o + 27, res, 1);
	}
	uint64_t runs = 0, bytes = 0;
	ops_scan(&I, I.base, &runs, &bytes);
	free(I.reg);
	free(I.cls);
	dm_mem_free(&m);
	return runs;
}

// the operand types come from the php 8.5.12 handler specs and the line from the largest pack file
static void test_op_fields(void) {
	CHECK(op_runs(OP_ECHO, 1, 0, 0, 1) == 1, "control: ten ECHO records with a CONST operand");
	CHECK(op_runs(OP_RECV, 0, 0, 8, 1) == 1, "control: RECV writes a CV result");
	CHECK(op_runs(OP_LAMBDA, 0, 0, 2, 1) == 1, "control: closure with no first operand");
	CHECK(op_runs(OP_ECHO, 0, 0, 0, 1) == 0, "near miss: ECHO with an UNUSED first operand");
	CHECK(op_runs(OP_ADD, 2, 0, 4, 1) == 0, "near miss: ADD needs a second operand, not UNUSED");
	CHECK(op_runs(OP_ECHO, 1, 0, 1, 1) == 0, "near miss: CONST as a result type");
	CHECK(op_runs(OP_ECHO, 1, 0, 0, 17000000) == 0, "near miss: line 17000000");
	CHECK(op_runs(OP_ECHO, 1, 0, 0, 0) == 0, "near miss: line 0");
	CHECK(op_runs(OP_ECHO, 1, 0, 0, 21931) == 1, "line at the pack bound is accepted");
	CHECK(op_runs(OP_ECHO, 1, 0, 0, 21932) == 0, "line past the pack bound is refused");
}

static uint64_t nonzero_in(const p4_img* I, uint64_t a, uint64_t b) {
	uint64_t n = 0;
	for (uint64_t o = a; o < b; o++) n += byte_at(I, o) != 0;
	return n;
}

// live mode on a synthetic dlmalloc heap at 0x2000: the stack string at 0x1000, the freed string at
// 0x2120 and the tail byte at 0x5000 stay out of the denominator; the same bytes claim in the
// structural mode, which is the control
static void test_live(void) {
	dm_mem m;
	p4_img I, J;
	img_init(&I, &m, 1 << 20);
	const uint64_t good = 0x800000000b885c8bULL;
	put_abc(&m, 0x1000, 1, 0x16, good, 0);
	put_abc(&m, 0x2010, 1, 0x16, good, 0);
	put_abc(&m, 0x2120, 1, 0x16, good, 0);
	put(&m, 0x2280, "\x01", 1);
	put(&m, 0x5000, "\x01", 1);
	uint64_t blocks[2][2] = {{0x2008, 0x2100}, {0x2208, 0x2300}}, ranges[1][2] = {{0x2100, 0x2200}};
	dm_alloc_map M;
	memset(&M, 0, sizeof M);
	M.blocks = blocks;
	M.nblocks = 2;
	M.ranges = ranges;
	M.nranges = 1;
	M.heap_base_used = 0x2000;
	M.a_max = 0x2300;
	M.trailing_free = 0x100;
	I.reg = calloc(m.size, 1);
	paint(&I, &M);
	census(&I);
	p4_regions R;
	memset(&R, 0, sizeof R);
	account_live(&I, &R);
	uint64_t live_nz, expl;
	live_sums(&R, &live_nz, &expl);
	CHECK(
		live_nz == nonzero_in(&I, 0x2008, 0x2100) + nonzero_in(&I, 0x2208, 0x2300),
		"denominator is the nonzero live payload bytes (%llu)", (unsigned long long) live_nz
	);
	CHECK(expl == nonzero_in(&I, 0x2010, 0x2028), "live string header and payload are explained");
	uint64_t freed_zend = 0, stack_zend = 0;
	for (int c = K_STR_HEAD; c < K_COUNT; c++) {
		freed_zend += R.nz[G_FREE][c];
		stack_zend += R.nz[G_NOHEAP][c];
	}
	CHECK(freed_zend == 0, "a stale string in a freed chunk is not explained");
	CHECK(stack_zend == 0, "a string below the heap base is not explained");
	CHECK(R.nz[G_TAIL][K_NONE] == 1, "the byte past the chain is tail");
	CHECK(live_nz < nonzero_in(&I, 0x1000, m.size), "non-live bytes sit outside the denominator");

	memset(&J, 0, sizeof J);
	J.m = &m;
	J.size = m.size;
	J.base = 0x1000;
	J.signed_char = 1;
	J.cls = calloc(m.size, 1);
	census(&J);
	CHECK(
		J.cls[0x2120] == K_STR_HEAD && J.cls[0x1000] == K_STR_HEAD,
		"control: the structural mode claims the freed and stack strings"
	);
	free(J.cls);
	free(I.reg);
	free(I.cls);
	dm_mem_free(&m);
}

// an inline hash table (class tables) with n slots and the uninitialized bucket's mask
static void put_inline(dm_mem* m, uint64_t h, uint64_t n) {
	put_u(m, h + P4_ARR_FLAGS, 8, 4);
	put_u(m, h + P4_ARR_MASK, P4_HT_MIN_MASK, 4);
	put_u(m, h + P4_ARR_DATA, 0x800, 4);
	put_u(m, h + P4_ARR_TSIZE, n, 4);
}

static void put_class(dm_mem* m, uint64_t c, uint64_t name) {
	put_u(m, c + CE_TYPE, P4_CLASS_USER, 1);
	put_u(m, c + CE_NAME, name, 4);
	put_u(m, c + CE_REFCOUNT, 1, 4);
	put_inline(m, c + CE_FTAB, 8);
	put_inline(m, c + CE_PROPINFO, 8);
	put_inline(m, c + CE_CONST, 8);
	put_u(m, c + CE_DEFOBJH, 0x800, 4);
}

static void put_object(dm_mem* m, uint64_t o, uint64_t ce) {
	put_u(m, o + P4_REF_REFCOUNT, 1, 4);
	put_u(m, o + P4_REF_TYPE_INFO, P4_IS_OBJECT, 4);
	put_u(m, o + OBJ_HANDLE, 1, 4);
	put_u(m, o + OBJ_CE, ce, 4);
	put_u(m, o + OBJ_HANDLERS, 0x800, 4);
}

static void put_func(dm_mem* m, uint64_t f, uint64_t name, uint64_t ops, uint64_t last) {
	put_u(m, f + FN_TYPE, P4_FUNC_USER, 1);
	put_u(m, f + FN_NAME, name, 4);
	put_u(m, f + FN_LAST, last, 4);
	put_u(m, f + FN_OPCODES, ops, 4);
}

static void put_ref(dm_mem* m, uint64_t r) {
	put_u(m, r + P4_REF_REFCOUNT, 1, 4);
	put_u(m, r + P4_REF_TYPE_INFO, P4_IS_REFERENCE | P4_GC_NOT_COLLECTABLE, 4);
	put_u(m, r + REF_VAL + P4_ZVAL_TYPE, 4, 1);
}

static void put_page(dm_mem* m, uint64_t p, uint64_t top) {
	put_u(m, p + VM_TOP, top, 4);
	put_u(m, p + VM_END, p + VM_PAGE, 4);
}

static void put_frame(dm_mem* m, uint64_t f, uint64_t func) {
	put_u(m, f + FR_OPLINE, 0x2000, 4);
	put_u(m, f + FR_FUNC, func, 4);
}

static void put_ops(dm_mem* m, uint64_t o, uint64_t k) {
	for (uint64_t i = 0; i < k; i++) put_op(m, o + i * OP_SIZE, i + 1);
}

static void test_class(void) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 1 << 20);
	put_abc(&m, 0x6400, 1, 0x16, 0x800000000b885c8bULL, 0);
	put_class(&m, 0x6000, 0x6400);
	CHECK(ok_class(&I, 0x6000), "class entry with a name and empty tables");
	put_u(&m, 0x6000 + CE_TYPE, 3, 1);
	CHECK(!ok_class(&I, 0x6000), "near miss: type 3 is not a class kind");
	put_u(&m, 0x6000 + CE_TYPE, P4_CLASS_USER, 1);
	put_u(&m, 0x6000 + CE_NAME, 0x6800, 4);
	CHECK(!ok_class(&I, 0x6000), "near miss: name is not a zend_string");
	put_u(&m, 0x6000 + CE_NAME, 0x6400, 4);
	put_u(&m, 0x6000 + CE_FTAB + P4_ARR_TSIZE, 12, 4);
	CHECK(!ok_class(&I, 0x6000), "near miss: function table of size 12");
	put_u(&m, 0x6000 + CE_FTAB + P4_ARR_TSIZE, 8, 4);
	put_u(&m, 0x6000 + CE_REFCOUNT, 0, 4);
	CHECK(!ok_class(&I, 0x6000), "near miss: refcount 0");
	free(I.cls);
	dm_mem_free(&m);
}

static void test_func(void) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 1 << 20);
	I.reg = malloc(m.size);
	memset(I.reg, G_LIVE, m.size);
	put_abc(&m, 0x6400, 1, 0x16, 0x800000000b885c8bULL, 0);
	put_ops(&m, 0x2000, 10);
	put_func(&m, 0x7000, 0x6400, 0x2000, 10);
	CHECK(ok_func(&I, 0x7000), "user function with ten valid opcodes");
	put_func(&m, 0x7000, 0x6400, 0x2002, 10);
	CHECK(!ok_func(&I, 0x7000), "near miss: opcodes 2 bytes off the record grid");
	put_func(&m, 0x7000, 0x6400, 0x2000, 11);
	CHECK(!ok_func(&I, 0x7000), "near miss: an eleventh record that is zero bytes");
	put_func(&m, 0x7000, 0x6800, 0x2000, 10);
	CHECK(!ok_func(&I, 0x7000), "near miss: name is not a zend_string");
	put_func(&m, 0x7000, 0x6400, 0x2000, 10);
	put_u(&m, 0x7000 + FN_TYPE, 3, 1);
	CHECK(!ok_func(&I, 0x7000), "near miss: type 3 is neither user nor internal");
	put_u(&m, 0x7000 + FN_TYPE, P4_FUNC_USER, 1);

	put_u(&m, 0x7400 + FN_TYPE, P4_FUNC_INTERNAL, 1);
	put_u(&m, 0x7400 + FN_NAME, 0x6400, 4);
	put_u(&m, 0x7400 + IFN_HANDLER, 0x40, 4);
	CHECK(ok_func(&I, 0x7400), "internal function with a handler index");
	put_u(&m, 0x7400 + IFN_HANDLER, 0, 4);
	CHECK(!ok_func(&I, 0x7400), "near miss: internal function without a handler");
	free(I.reg);
	free(I.cls);
	dm_mem_free(&m);
}

static void test_object(void) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 1 << 20);
	I.reg = malloc(m.size);
	memset(I.reg, G_LIVE, m.size);
	put_abc(&m, 0x6400, 1, 0x16, 0x800000000b885c8bULL, 0);
	put_class(&m, 0x6000, 0x6400);
	put_object(&m, 0x6900, 0x6000);
	CHECK(ok_object(&I, 0x6900), "object of a class with no declared properties");
	put_u(&m, 0x6900 + P4_REF_TYPE_INFO, P4_IS_ARRAY, 4);
	CHECK(!ok_object(&I, 0x6900), "near miss: type info of an array");
	put_u(&m, 0x6900 + P4_REF_TYPE_INFO, P4_IS_OBJECT, 4);
	put_u(&m, 0x6900 + OBJ_HANDLE, 0, 4);
	CHECK(!ok_object(&I, 0x6900), "near miss: handle 0");
	put_u(&m, 0x6900 + OBJ_HANDLE, 1, 4);
	put_u(&m, 0x6900 + OBJ_HANDLERS, 0x2000, 4);
	CHECK(!ok_object(&I, 0x6900), "near miss: handlers in the heap, not static data");
	put_u(&m, 0x6900 + OBJ_HANDLERS, 0x800, 4);
	put_u(&m, 0x6900 + OBJ_CE, 0x6800, 4);
	CHECK(!ok_object(&I, 0x6900), "near miss: ce is not a class entry");
	free(I.reg);
	free(I.cls);
	dm_mem_free(&m);
}

static void test_ref(void) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 1 << 20);
	put_ref(&m, 0x7800);
	CHECK(ok_ref(&I, 0x7800), "reference to a long");
	put_u(&m, 0x7800 + P4_REF_TYPE_INFO, P4_IS_STRING | P4_GC_NOT_COLLECTABLE, 4);
	CHECK(!ok_ref(&I, 0x7800), "near miss: gc type of a string");
	put_u(&m, 0x7800 + P4_REF_TYPE_INFO, P4_IS_REFERENCE | P4_GC_NOT_COLLECTABLE, 4);
	put_u(&m, 0x7800 + REF_VAL + P4_ZVAL_TYPE, P4_IS_REFERENCE, 1);
	CHECK(!ok_ref(&I, 0x7800), "near miss: a reference inside a reference");
	put_u(&m, 0x7800 + REF_VAL + P4_ZVAL_TYPE, P4_IS_STRING, 1);
	put_u(&m, 0x7800 + REF_VAL, 0x3000, 4);
	CHECK(!ok_ref(&I, 0x7800), "near miss: string value that is not a zend_string");
	put_u(&m, 0x7800 + P4_REF_REFCOUNT, 0, 4);
	CHECK(!ok_ref(&I, 0x7800), "near miss: refcount 0");
	free(I.cls);
	dm_mem_free(&m);
}

static void test_page_frame(void) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 1 << 20);
	I.reg = malloc(m.size);
	memset(I.reg, G_LIVE, m.size);
	put_abc(&m, 0x6400, 1, 0x16, 0x800000000b885c8bULL, 0);
	put_ops(&m, 0x2000, 10);
	put_func(&m, 0x7000, 0x6400, 0x2000, 10);
	put_page(&m, 0x3000, 0x3060);
	CHECK(ok_page(&I, 0x3000), "vm stack page with 256 KiB and an aligned top");
	put_u(&m, 0x3000 + VM_END, 0x3000 + 0x30000, 4);
	CHECK(!ok_page(&I, 0x3000), "near miss: page size not a multiple of 256 KiB");
	put_page(&m, 0x3000, 0x3018);
	CHECK(!ok_page(&I, 0x3000), "near miss: top off the 16-byte slot grid");
	put_page(&m, 0x3000, 0x43010);
	CHECK(!ok_page(&I, 0x3000), "near miss: top past end");
	put_page(&m, 0x3000, 0x3060);
	put_u(&m, 0x3000 + VM_PREV, 0x1234, 4);
	CHECK(!ok_page(&I, 0x3000), "near miss: prev page that is not a page");
	put_u(&m, 0x3000 + VM_PREV, 0, 4);

	put_frame(&m, 0x3010, 0x7000);
	CHECK(ok_frame(&I, 0x3010, 0x3010, 0x3060), "frame with a valid opline and function");
	CHECK(!ok_frame(&I, 0x3012, 0x3010, 0x3060), "near miss: frame 2 bytes off the slot grid");
	CHECK(!ok_frame(&I, 0x3050, 0x3010, 0x3060), "near miss: frame that runs past top");
	put_u(&m, 0x3010 + FR_OPLINE, 0x2002, 4);
	CHECK(!ok_frame(&I, 0x3010, 0x3010, 0x3060), "near miss: opline off the record grid");
	put_u(&m, 0x3010 + FR_OPLINE, 0x2000, 4);
	put_u(&m, 0x3010 + FR_FUNC, 0x7004, 4);
	CHECK(!ok_frame(&I, 0x3010, 0x3010, 0x3060), "near miss: func is not a function header");
	put_u(&m, 0x3010 + FR_FUNC, 0x7000, 4);
	put_u(&m, 0x3010 + FR_THIS + P4_ZVAL_TYPE, P4_IS_OBJECT, 1);
	put_u(&m, 0x3010 + FR_THIS + P4_ZVAL_TYPE + 1, 3, 1);
	put_u(&m, 0x3010 + FR_THIS, 0x2800, 4);
	CHECK(!ok_frame(&I, 0x3010, 0x3010, 0x3060), "near miss: This typed object over a non-object");
	free(I.reg);
	free(I.cls);
	dm_mem_free(&m);
}

// a class, a function, an object, a reference, a vm stack page with one frame and one argument slot
static void test_structs(void) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 1 << 20);
	I.reg = malloc(m.size);
	memset(I.reg, G_LIVE, m.size);
	put_abc(&m, 0x6400, 1, 0x16, 0x800000000b885c8bULL, 0);
	put_class(&m, 0x6000, 0x6400);
	put_ops(&m, 0x2000, 10);
	put_func(&m, 0x7000, 0x6400, 0x2000, 10);
	put_object(&m, 0x6900, 0x6000);
	put_ref(&m, 0x7800);
	put_page(&m, 0x3000, 0x3060);
	put_frame(&m, 0x3010, 0x7000);
	put_u(&m, 0x3040 + P4_ZVAL_TYPE, 4, 1);
	// census_main order: the op runs are claimed first, so their bytes never read as headers
	uint64_t runs = 0, bytes = 0;
	ops_scan(&I, I.base, &runs, &bytes);
	recognize_structs(&I);
	CHECK(I.cls[0x6000] == K_CLASS && I.cls[0x6000 + CE_BYTES - 1] == K_CLASS, "class claimed");
	CHECK(I.cls[0x7000] == K_FUNC && I.cls[0x7000 + FN_OP_BYTES - 1] == K_FUNC, "function claimed");
	CHECK(I.cls[0x6900] == K_OBJECT && I.cls[0x6900 + 47] == K_OBJECT, "object claimed");
	CHECK(I.cls[0x7800] == K_REF && I.cls[0x7800 + REF_BYTES - 1] == K_REF, "reference claimed");
	CHECK(I.cls[0x3000] == K_VMSTACK && I.cls[0x300f] == K_VMSTACK, "vm stack header claimed");
	CHECK(I.cls[0x3010] == K_FRAME && I.cls[0x3010 + FR_BYTES - 1] == K_FRAME, "frame claimed");
	CHECK(I.cls[0x3040] == K_VMSTACK, "argument slot claimed as a zval");
	CHECK(I.st.rec[R_CLASS] == 1 && I.st.rec[R_FUNC] == 1 && I.st.rec[R_OBJECT] == 1, "one each");
	CHECK(I.st.rec[R_REF] == 1 && I.st.rec[R_PAGE] == 1 && I.st.rec[R_FRAME] == 1, "one each");
	for (int r = 0; r < R_ZVAL; r++)
		CHECK(I.st.ctrl[r] == 0, "control %d off the grid finds none", r);
	free(I.reg);
	free(I.cls);
	dm_mem_free(&m);
}

// a 2 MiB heap block of text is a chunk; a chunk is text at 95% printable bytes, UTF-8 counted
static void test_text(void) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 2 << 20);
	for (uint64_t i = 0; i < 100; i++) put(&m, 0x9000 + i, "a", 1);
	CHECK(text_block(&I, 0x9000, 0x9064), "100 printable bytes are text");
	for (uint64_t i = 0; i < 95; i++) put(&m, 0xa000 + i, "a", 1);
	CHECK(text_block(&I, 0xa000, 0xa064), "95 of 100 bytes is the boundary, text");
	for (uint64_t i = 0; i < 94; i++) put(&m, 0xb000 + i, "a", 1);
	CHECK(!text_block(&I, 0xb000, 0xb064), "94 of 100 bytes is below the boundary");
	for (uint64_t i = 0; i < 50; i++) put(&m, 0xc000 + 2 * i, "\xc3\xa9", 2);
	CHECK(text_block(&I, 0xc000, 0xc064), "fifty UTF-8 two-byte characters are text");
	for (uint64_t i = 0; i < 10; i++) put(&m, 0xd000 + i, "\xff", 1);
	for (uint64_t i = 10; i < 100; i++) put(&m, 0xd000 + i, "a", 1);
	CHECK(!text_block(&I, 0xd000, 0xd064), "a lone 0xff byte is not text");

	dm_alloc_map M;
	memset(&M, 0, sizeof M);
	uint64_t blocks[2][2] = {{0x9000, 0x9064}, {0xb000, 0xb064}};
	M.blocks = blocks;
	M.nblocks = 2;
	I.reg = malloc(m.size);
	memset(I.reg, G_LIVE, m.size);
	recognize_text(&I, &M);
	CHECK(I.cls[0x9000] == K_TEXT && I.cls[0x9063] == K_TEXT, "text block claimed");
	CHECK(I.cls[0xb000] == K_NONE, "non-text block left unclaimed");
	CHECK(I.st.rec[R_TEXT] == 1, "one text block counted");
	free(I.reg);
	free(I.cls);
	dm_mem_free(&m);
}

// a constant operand names the zval at opline + offset; other operand kinds and far offsets say so
static void test_lit(void) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 1 << 20);
	put_u(&m, 0x2000 + 4, 0x100, 4);
	put_u(&m, 0x2000 + 25, 1, 1);
	put_u(&m, 0x2000 + 0x100 + P4_ZVAL_TYPE, 4, 1);
	CHECK(lit_type(&I, 0x2000, 25, 4) == 4, "constant operand names a long");
	put_u(&m, 0x2000 + 25, 2, 1);
	CHECK(lit_type(&I, 0x2000, 25, 4) == -1, "a temporary operand is not a literal");
	put_u(&m, 0x2000 + 25, 1, 1);
	put_u(&m, 0x2000 + 4, 0x7fffff00, 4);
	CHECK(lit_type(&I, 0x2000, 25, 4) == -2, "literal past the image");
	free(I.cls);
	dm_mem_free(&m);
}

// dlmalloc's malloc_state fields, read at their offsets
static void test_mstate(void) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 1 << 20);
	put_u(&m, 0x2000 + MS_TOPSIZE, 2000, 4);
	put_u(&m, 0x2000 + MS_FOOTPRINT, 3451536, 4);
	put_u(&m, 0x2000 + MS_MAX_FOOTPRINT, 3451536, 4);
	put_u(&m, 0x2000 + MS_SEG, 0x1000, 4);
	put_u(&m, 0x2000 + MS_SEG + 4, 3451536, 4);
	p4_mstate ms;
	ms_read(&I, 0x2000, &ms);
	CHECK(
		ms.present && ms.topsize == 2000 && ms.footprint == 3451536 && ms.max_footprint == 3451536,
		"mstate top and footprint read at their offsets"
	);
	CHECK(ms.seg_base == 0x1000 && ms.seg_size == 3451536, "mstate segment read");
	ms_read(&I, (1 << 20) - 100, &ms);
	CHECK(!ms.present, "an mstate that runs past the image is not read");
	free(I.cls);
	dm_mem_free(&m);
}

// usable classes round up past 256 bytes; a shape reads four words as zero, small, heap, static,
// other
static void test_rank_keys(void) {
	CHECK(usable_class(24) == 24 && usable_class(256) == 256, "small usable sizes keep their size");
	CHECK(
		usable_class(300) == 512 && usable_class(513) == 1024,
		"large sizes round up to a power of two"
	);

	dm_mem m;
	p4_img I;
	img_init(&I, &m, 1 << 20);
	I.base = 0x20000;
	put_u(&m, 0x2000, 0x12340, 8);
	put_u(&m, 0x2008, 0, 8);
	put_u(&m, 0x2010, 5, 8);
	put_u(&m, 0x2018, 0xdeadbeef, 8);
	char sh[5];
	shape_of(&I, 0x2000, 32, 0x30000, 0x80000, sh);
	CHECK(strcmp(sh, "s0io") == 0, "shape of four words (got %s)", sh);
	shape_of(&I, 0x2000, 12, 0x30000, 0x80000, sh);
	CHECK(strcmp(sh, "s0--") == 0, "words past the usable size are '-' (got %s)", sh);
	put_u(&m, 0x2000, 0x40000, 8);
	shape_of(&I, 0x2000, 32, 0x30000, 0x80000, sh);
	CHECK(sh[0] == 'h', "a word in the heap range is a heap pointer (got %s)", sh);
	free(I.cls);
	dm_mem_free(&m);
}

static void put_ev(
	uint8_t* r, uint32_t kind, uint32_t addr, uint32_t req, uint32_t usable, uint32_t epoch
) {
	uint32_t f[5] = {kind, addr, req, usable, epoch};
	for (int i = 0; i < 5; i++)
		for (int b = 0; b < 4; b++) r[4 * i + b] = (uint8_t) (f[i] >> (8 * b));
}

// the ledger replay keeps the last allocation of each live address and drops frees
static void test_ledger(void) {
	uint8_t r[3 * LG_REC];
	put_ev(r, 1, 0x2000, 10, 24, 1);
	put_ev(r + LG_REC, 2, 0x2000, 0, 0, 2);
	put_ev(r + 2 * LG_REC, 4, 0x3000, 40, 48, 3);
	lg_map* L = lg_build(r, 2);
	lg_ev e;
	CHECK(L && !lg_find(L, 0x2000, &e), "a freed address is not live");
	lg_free(L);
	L = lg_build(r, 3);
	CHECK(
		L && lg_find(L, 0x3000, &e) && e.kind == 4 && e.requested == 40 && e.epoch == 3,
		"a live allocation keeps its kind, request and epoch"
	);
	CHECK(L && !lg_find(L, 0x4000, &e), "an address with no record is not found");
	lg_free(L);
	L = lg_build(NULL, 0);
	CHECK(L && !lg_find(L, 0x3000, &e), "no ledger means no records");
	lg_free(L);
}

// the unknown clusters of two blocks: the zero block zeroes to the same bytes, the random block
// does not
static void test_rank(void) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 1 << 20);
	uint64_t s = 0x9e3779b97f4a7c15ull;
	for (uint64_t i = 0; i < 256; i++) {
		s = s * 6364136223846793005ull + 1442695040888963407ull;
		uint8_t b = (uint8_t) (s >> 56);
		put(&m, 0x4000 + i, &b, 1);
	}
	dm_alloc_map M;
	memset(&M, 0, sizeof M);
	uint64_t blocks[2][2] = {{0x2000, 0x2040}, {0x4000, 0x4100}};
	M.blocks = blocks;
	M.nblocks = 2;
	M.heap_base_used = 0x2000;
	M.a_max = 0x4100;
	lg_map* L = lg_build(NULL, 0);
	rk_set S = {0};
	rk_img info;
	int rc = rank_image(&I, &M, L, &S, 0, &info);
	CHECK(
		rc == DM_OK && info.live == 64 + 256 && S.n == 2, "two unknown clusters (rc %d, n %zu)", rc,
		S.n
	);
	CHECK(info.e0 > 0 && info.measured == 2, "both clusters measured against the live image");
	for (size_t i = 0; i < S.n; i++) {
		rk_cluster* c = &S.c[i];
		if (c->raw == 64)
			CHECK(c->measured && c->retained == 0, "zero block retains nothing");
		else
			CHECK(
				c->raw == 256 && c->measured && c->retained > 100, "random block retains its bytes"
			);
	}
	rk_set G = {0};
	rc = rk_merge(&G, &S, "img-a");
	rc = rc || rk_merge(&G, &S, "img-b");
	CHECK(rc == DM_OK && G.n == 2, "merging two images keeps one row per cluster");
	for (size_t i = 0; i < G.n; i++) {
		CHECK(G.c[i].images == 2 && G.c[i].measured == 2, "a cluster counts its images");
		CHECK(
			G.c[i].nex == 2 && strcmp(G.c[i].ex[0].img, "img-a") == 0,
			"examples keep the first image"
		);
	}
	rk_free(&S);
	rk_free(&G);
	lg_free(L);
	free(I.cls);
	dm_mem_free(&m);
}

// the recognizers claim the bytes they validate before the ranking counts the unknown ones
static void test_rank_claims(void) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 1 << 20);
	put_abc(&m, 0x2000, 1, 0x16, 0x800000000b885c8bULL, 0);
	dm_alloc_map M;
	memset(&M, 0, sizeof M);
	uint64_t blocks[2][2] = {{0x2000, 0x2020}, {0x4000, 0x4040}};
	M.blocks = blocks;
	M.nblocks = 2;
	M.heap_base_used = 0x2000;
	M.a_max = 0x4040;
	I.reg = malloc(m.size);
	live_classes(&I, &M);
	CHECK(I.cls[0x2000] == K_STR_HEAD, "a valid string header is claimed before ranking");
	lg_map* L = lg_build(NULL, 0);
	rk_set S = {0};
	rk_img info;
	int rc = rank_image(&I, &M, L, &S, 0, &info);
	uint64_t expect = 0;
	for (uint64_t j = 0x2000; j < 0x2020; j++) expect += I.cls[j] == K_NONE;
	for (uint64_t j = 0x4000; j < 0x4040; j++) expect += I.cls[j] == K_NONE;
	CHECK(
		rc == DM_OK && info.unknown == expect && expect > 0 && expect < 0x60,
		"claimed bytes are not unknown (unknown %llu, expected %llu)",
		(unsigned long long) info.unknown, (unsigned long long) expect
	);
	rk_free(&S);
	lg_free(L);
	free(I.reg);
	free(I.cls);
	dm_mem_free(&m);
}

// the census row reports the allocator fields and the mstate next to the live classes
static void test_census_row(void) {
	dm_mem m;
	p4_img I;
	img_init(&I, &m, 1 << 20);
	p4_regions R;
	memset(&R, 0, sizeof R);
	dm_alloc_map M;
	memset(&M, 0, sizeof M);
	strcpy(M.family, "dlmalloc");
	strcpy(M.mode, "authoritative");
	M.top_bytes = 2000;
	M.trailing_free = 2000;
	p4_mstate ms = {.present = 1, .addr = 0x2000, .topsize = 2000, .footprint = 3451536};
	cJSON* o = live_row(&I, &R, &M, &ms, "chain", "0000-r1-boot.mem");
	cJSON* al = cJSON_GetObjectItem(o, "allocator");
	CHECK(
		al && cJSON_GetObjectItem(al, "top_bytes") &&
			cJSON_GetObjectItem(al, "top_bytes")->valuedouble == 2000,
		"census row carries top_bytes"
	);
	cJSON* mj = al ? cJSON_GetObjectItem(al, "mstate") : NULL;
	CHECK(
		mj && cJSON_GetObjectItem(mj, "footprint") &&
			cJSON_GetObjectItem(mj, "footprint")->valuedouble == 3451536,
		"census row carries mstate footprint"
	);
	cJSON_Delete(o);
	free(I.cls);
	dm_mem_free(&m);
}

int main(void) {
	test_mstate();
	test_rank_keys();
	test_ledger();
	test_rank();
	test_rank_claims();
	test_census_row();
	test_hash();
	test_strings();
	test_mixed();
	test_packed_uninit();
	test_census();
	test_alias_zval();
	test_ops();
	test_op_fields();
	test_live();
	test_class();
	test_func();
	test_object();
	test_ref();
	test_page_frame();
	test_structs();
	test_text();
	test_lit();
	printf("test_p4zend: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
