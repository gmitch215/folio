#include "p4zend.h"
#include "p4zend_ops.h"

#include "../../vendor/cjson/cJSON.h"
#include "engine.h"
#include "stage.h"
#include "util.h"
#include "zstd.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// refcounts above this are garbage in a php heap
#define MAX_RC (1u << 20)
#define MAX_STR (1u << 28)
#define INEX_CAP 4096

// the structural mode prints the classes up to K_HASH; the rest are live-mode classes
#define K_STRUCT_COUNT (K_HASH + 1)

static const char* const k_name[K_COUNT] = {
	"unclaimed",    "static",     "string_header", "string_payload", "array_header", "buckets",
	"packed_zvals", "hash_index", "op_arrays",     "class_entry",    "function",     "object",
	"reference",    "vm_stack",   "frame",         "text_heuristic"
};

// typed classes explain a live byte; the text heuristic is reported beside them, never inside
static int typed(int c) {
	return c >= K_STR_HEAD && c != K_TEXT;
}

#define TEXT_MIN_PCT 95
#define MAX_PROPS (1u << 16)
#define MAX_FN_INDEX (1u << 20)
#define MAX_OPS (1u << 20)
#define MAX_HANDLE (1u << 24)
#define MAX_ARGS (1u << 16)
#define OPSAMP_EVERY 500
#define OPSAMP_RECS 8

static const char* const g_name[G_COUNT] = {"static", "nonheap",    "live",
											"freed",  "chunk_meta", "tail"};

static const char* const a_name[A_COUNT] = {
	"ok",     "header_size",  "refcount", "gc_type",   "flags",      "table_size", "counts",
	"uninit", "data_pointer", "layout",   "zval_type", "bucket_key", "nelem"
};

typedef struct {
	uint64_t tot[G_COUNT][K_COUNT], nz[G_COUNT][K_COUNT];
} p4_regions;

static uint64_t djb_add(uint64_t h, uint8_t c, int signed_char) {
	return h * 33 + (signed_char ? (uint64_t) (int64_t) (int8_t) c : (uint64_t) c);
}

uint64_t dm_p4_str_hash(const uint8_t* s, size_t n, int signed_char) {
	uint64_t h = 5381;
	for (size_t i = 0; i < n; i++) h = djb_add(h, s[i], signed_char);
	return h | (1ULL << 63);
}

// #region image

static uint8_t byte_at(const p4_img* I, uint64_t off) {
	const uint8_t* pg = dm_mem_page(I->m, (uint32_t) (off / DM_PAGE));
	return pg ? pg[off % DM_PAGE] : 0;
}

// little-endian read; the caller checks off + n <= size
static uint64_t rd(const p4_img* I, uint64_t off, int n) {
	uint64_t v = 0;
	for (int i = 0; i < n; i++) v |= (uint64_t) byte_at(I, off + (uint64_t) i) << (8 * i);
	return v;
}

static uint64_t img_hash(const p4_img* I, uint64_t off, uint64_t n, int signed_char) {
	uint64_t h = 5381;
	for (uint64_t i = 0; i < n; i++) h = djb_add(h, byte_at(I, off + i), signed_char);
	return h | (1ULL << 63);
}

static void claim(p4_img* I, uint64_t a, uint64_t b, int k) {
	if (b > I->size) b = I->size;
	if (a < I->base || a >= b) return;
	for (uint64_t i = a; i < b; i++)
		if (!I->cls[i]) I->cls[i] = (uint8_t) k;
}

// live mode claims only bytes of live payloads, so freed and metadata bytes stay unexplained
static int may_claim(const p4_img* I, uint64_t p) {
	return !I->reg || I->reg[p] == G_LIVE;
}

static void fill(p4_img* I, uint64_t a, uint64_t b, int g) {
	if (a < I->base) a = I->base;
	if (b > I->size) b = I->size;
	for (uint64_t o = a; o < b; o++) I->reg[o] = (uint8_t) g;
}

// labels every byte by where the chain walk puts it; bytes past the chain are the tail
static void paint(p4_img* I, const dm_alloc_map* M) {
	uint64_t hb = M->heap_base_used, last = M->a_max ? M->a_max : hb;
	uint64_t span = last + M->trailing_free;
	for (uint64_t o = 0; o < I->size; o++)
		I->reg[o] = o < I->base ? G_STATIC : o < hb ? G_NOHEAP : o < span ? G_META : G_TAIL;
	for (size_t i = 0; i < M->nblocks; i++) fill(I, M->blocks[i][0], M->blocks[i][1], G_LIVE);
	for (size_t i = 0; i < M->nranges; i++) fill(I, M->ranges[i][0], M->ranges[i][1], G_FREE);
}

// #endregion

// #region recognizers

// a zend_string at p: refcount, GC type, a NUL after val, and h either 0 or the hash of the bytes
static int str_at(const p4_img* I, uint64_t p, uint64_t* len, uint64_t* h, p4_stats* S) {
	if (p > I->size || I->size - p < P4_STR_VAL + 1) return 0;
	uint64_t rc = rd(I, p + P4_REF_REFCOUNT, 4), ti = rd(I, p + P4_REF_TYPE_INFO, 4);
	if (rc < 1 || rc > MAX_RC) return 0;
	if ((ti & P4_GC_TYPE_MASK) != P4_IS_STRING || !(ti & P4_GC_NOT_COLLECTABLE)) return 0;
	if (ti & ~(uint64_t) (P4_GC_TYPE_MASK | P4_GC_FLAGS_MASK)) return 0;
	uint64_t hv = rd(I, p + P4_STR_H, 8), n = rd(I, p + P4_STR_LEN, 4);
	if (n > MAX_STR || n >= I->size - p - P4_STR_VAL) return 0;
	if (byte_at(I, p + P4_STR_VAL + n)) return 0;
	if (hv && !(hv >> 63)) return 0;
	if (hv) {
		uint64_t hs = img_hash(I, p + P4_STR_VAL, n, 1), hu = img_hash(I, p + P4_STR_VAL, n, 0);
		if (S) {
			S->strings_hashed++;
			if (hs == hv) S->hash_match_signed++;
			if (hu == hv) S->hash_match_unsigned++;
			if (hs != hu) S->hash_discriminating++;
		}
		if (hv != (I->signed_char ? hs : hu)) return 0;
	}
	*len = n;
	*h = hv;
	return 1;
}

// header words in range with the GC type of a string or an array
static int shape_at(const p4_img* I, uint64_t p, uint64_t type) {
	uint64_t rc = rd(I, p + P4_REF_REFCOUNT, 4), ti = rd(I, p + P4_REF_TYPE_INFO, 4);
	if (rc < 1 || rc > MAX_RC || (ti & P4_GC_TYPE_MASK) != type) return 0;
	if (type == P4_IS_ARRAY) return 1;
	return (ti & P4_GC_NOT_COLLECTABLE) && !(ti & ~(uint64_t) (P4_GC_TYPE_MASK | P4_GC_FLAGS_MASK));
}

// a HashTable header at p and its data, or the first check it fails
static int arr_check(const p4_img* I, uint64_t p, p4_arr* a) {
	a->hdr = p;
	a->bad = 0;
	if (p > I->size || I->size - p < P4_ARR_SIZE) return A_SIZE;
	uint64_t rc = rd(I, p + P4_REF_REFCOUNT, 4), ti = rd(I, p + P4_REF_TYPE_INFO, 4);
	uint64_t fl = rd(I, p + P4_ARR_FLAGS, 4);
	if (rc < 1 || rc > MAX_RC) return A_REFCOUNT;
	// bits 10 and up hold the gc root buffer index on a collectable array
	if ((ti & P4_GC_TYPE_MASK) != P4_IS_ARRAY) return A_GCTYPE;
	if ((fl >> 24) || ((fl >> 8) & 0xff)) return A_FLAGS; // _unused and _unused2 are zero
	uint64_t mask = rd(I, p + P4_ARR_MASK, 4), data = rd(I, p + P4_ARR_DATA, 4);
	uint64_t used = rd(I, p + P4_ARR_NUSED, 4), nel = rd(I, p + P4_ARR_NELEM, 4);
	uint64_t n = rd(I, p + P4_ARR_TSIZE, 4), ip = rd(I, p + P4_ARR_IPTR, 4);
	uint8_t flags = (uint8_t) fl;
	if (n < P4_HT_MIN_SIZE || n > P4_HT_MAX_SIZE || (n & (n - 1))) return A_TSIZE;
	if (used > n || nel > used || ip > used) return A_COUNTS;
	if (flags & P4_HASH_UNINIT) {
		// the shared uninitialized bucket is static data
		if (mask != P4_HT_MIN_MASK || used || nel || data == 0 || data >= I->base) return A_UNINIT;
		a->kind = 0;
		a->data = data;
		a->n = n;
		return A_OK;
	}
	if (data > I->size || (data & 7)) return A_DATA;
	if (flags & P4_HASH_PACKED) {
		if (mask != P4_HT_MIN_MASK || data < I->base + 8 || I->size - data < 16 * n)
			return A_LAYOUT;
		a->kind = 1;
	}
	else {
		uint32_t want = 0u - (uint32_t) (2 * n);
		if (mask != want || data < I->base + 8 * n || I->size - data < 32 * n) return A_LAYOUT;
		a->kind = 2;
	}
	uint64_t stride = a->kind == 1 ? P4_ZVAL_SIZE : P4_BKT_SIZE, live = 0;
	for (uint64_t i = 0; i < used; i++) {
		uint64_t e = data + i * stride;
		uint64_t t = byte_at(I, e + P4_ZVAL_TYPE);
		if (t == 0) continue;
		if (t > P4_IS_MAX_TYPE) {
			a->bad = e;
			return A_ZVAL;
		}
		live++;
		if (a->kind != 2) continue;
		uint64_t key = rd(I, e + P4_BKT_KEY, 4), h = rd(I, e + P4_BKT_H, 8);
		if (!key) continue;
		uint64_t kl, kh;
		if (!str_at(I, key, &kl, &kh, NULL) || !kh || kh != h) {
			a->bad = e;
			return A_KEY;
		}
	}
	if (live != nel) return A_NELEM;
	a->data = data;
	a->n = n;
	return A_OK;
}

// rebuilds the hash index from the buckets in insertion order, as zend_hash_rehash does, and
// counts the slots and chain links that match what the image holds
static void rebuild_check(p4_img* I, const p4_arr* a, uint64_t used) {
	uint64_t n = a->n, d = a->data, bad_slots = 0, bad_links = 0;
	uint32_t* slot = malloc(2 * n * sizeof *slot);
	if (!slot) return;
	for (uint64_t k = 0; k < 2 * n; k++) slot[k] = 0xffffffffu;
	uint32_t mask = 0u - (uint32_t) (2 * n);
	for (uint64_t i = 0; i < used; i++) {
		uint64_t e = d + i * P4_BKT_SIZE;
		if (!byte_at(I, e + P4_ZVAL_TYPE)) continue;
		int32_t ni = (int32_t) ((uint32_t) rd(I, e + P4_BKT_H, 8) | mask);
		uint64_t pos = (uint64_t) ((int64_t) ni + (int64_t) (2 * n));
		uint32_t want = slot[pos], have = (uint32_t) rd(I, e + P4_ZVAL_NEXT, 4);
		I->st.next_links++;
		if (want == have)
			I->st.next_match++;
		else
			bad_links++;
		slot[pos] = (uint32_t) (P4_BKT_SIZE * i); // wasm32: slots hold byte offsets
	}
	for (uint64_t k = 0; k < 2 * n; k++) {
		I->st.slots++;
		if ((uint32_t) rd(I, d - 8 * n + 4 * k, 4) == slot[k])
			I->st.slots_match++;
		else
			bad_slots++;
	}
	free(slot);
	if (!bad_slots && !bad_links) {
		I->st.mixed_exact++;
		return;
	}
	if (!I->reg) return;
	int g = I->reg[a->hdr];
	I->st.inexact[g]++;
	if (I->ninex >= INEX_CAP) return;
	if (!I->inex) I->inex = malloc(INEX_CAP * sizeof *I->inex);
	if (I->inex) I->inex[I->ninex++] = (p4_inex){a->hdr, d, n, used, bad_slots, bad_links, g};
}

// #endregion

// #region census

static void do_array(p4_img* I, uint64_t p, const p4_arr* a, uint64_t used) {
	int claimable = may_claim(I, p);
	if (claimable) claim(I, p, p + P4_ARR_SIZE, K_ARR_HEAD);
	uint64_t n = a->n, d = a->data;
	if (a->kind == 0) {
		I->st.uninit++;
		return;
	}
	if (a->kind == 1) {
		I->st.packed++;
		if (claimable) {
			claim(I, d - 8, d, K_HASH);
			claim(I, d, d + P4_ZVAL_SIZE * n, K_ZVALS);
		}
		return;
	}
	I->st.mixed++;
	if (claimable) {
		claim(I, d - 8 * n, d, K_HASH);
		claim(I, d, d + P4_BKT_SIZE * n, K_BUCKETS);
	}
	rebuild_check(I, a, used);
}

static void census(p4_img* I) {
	for (uint64_t p = I->base; p + P4_ARR_SIZE <= I->size; p += 8) {
		if (!dm_mem_page(I->m, (uint32_t) (p / DM_PAGE)) || I->cls[p]) continue;
		p4_arr a;
		int why = arr_check(I, p, &a);
		if (why != A_OK) {
			if (shape_at(I, p, P4_IS_ARRAY)) {
				I->st.near_arr++;
				if (I->reg) I->st.fail_arr[I->reg[p]][why]++;
				if (I->reg && I->reg[p] == G_LIVE && I->nsamp[why] < SAMP_CAP) {
					I->samp_bad[why][I->nsamp[why]] = a.bad;
					I->samp[why][I->nsamp[why]++] = p;
				}
			}
			continue;
		}
		if (I->reg) I->st.valid_arr[I->reg[p]]++;
		do_array(I, p, &a, rd(I, p + P4_ARR_NUSED, 4));
	}
	for (uint64_t p = I->base; p + P4_STR_VAL + 1 <= I->size; p += 8) {
		if (!dm_mem_page(I->m, (uint32_t) (p / DM_PAGE)) || I->cls[p]) continue;
		uint64_t n, h;
		if (!str_at(I, p, &n, &h, &I->st)) {
			if (shape_at(I, p, P4_IS_STRING)) {
				I->st.near_str++;
				if (I->reg) I->st.fail_str[I->reg[p]]++;
			}
			continue;
		}
		I->st.strings++;
		if (!may_claim(I, p)) continue;
		claim(I, p, p + P4_STR_VAL, K_STR_HEAD);
		claim(I, p + P4_STR_VAL, p + ((P4_STR_VAL + n + 1 + 7) & ~7ULL), K_STR_PAYLOAD);
	}
}

// #endregion

// #region output

#define BANDS 128

typedef struct {
	const char *chain, *file;
	uint64_t tot[K_COUNT], nz[K_COUNT];
	uint64_t band[BANDS]; // unclaimed nonzero bytes per MiB above the data extent
} p4_row;

static void account(const p4_img* I, p4_row* r) {
	for (uint64_t pg = 0; pg * DM_PAGE < I->size; pg++) {
		const uint8_t* P = dm_mem_page(I->m, (uint32_t) pg);
		for (uint64_t k = 0; k < DM_PAGE; k++) {
			uint64_t off = pg * DM_PAGE + k;
			if (off >= I->size) break;
			int c = off < I->base ? K_STATIC : I->cls[off];
			r->tot[c]++;
			if (!P || !P[k]) continue;
			r->nz[c]++;
			if (c != K_NONE) continue;
			uint64_t b = (off - I->base) >> 20;
			r->band[b < BANDS ? b : BANDS - 1]++;
		}
	}
}

static cJSON* row_json(const p4_img* I, const p4_row* r) {
	cJSON *o = cJSON_CreateObject(), *cls = cJSON_CreateObject();
	uint64_t heap_nz = 0, expl_nz = 0;
	for (int c = K_NONE; c < K_STRUCT_COUNT; c++) {
		cJSON* e = cJSON_CreateObject();
		cJSON_AddNumberToObject(e, "bytes", (double) r->tot[c]);
		cJSON_AddNumberToObject(e, "nonzero", (double) r->nz[c]);
		cJSON_AddItemToObject(cls, k_name[c], e);
		if (c != K_STATIC) heap_nz += r->nz[c];
		if (c >= K_STR_HEAD) expl_nz += r->nz[c];
	}
	cJSON_AddStringToObject(o, "chain", r->chain);
	cJSON_AddStringToObject(o, "image", r->file);
	cJSON_AddNumberToObject(o, "bytes", (double) I->size);
	cJSON_AddNumberToObject(o, "heap_base", (double) I->base);
	cJSON_AddNumberToObject(o, "heap_nonzero_bytes", (double) heap_nz);
	cJSON_AddNumberToObject(o, "explained_nonzero_bytes", (double) expl_nz);
	cJSON_AddItemToObject(o, "classes", cls);
	cJSON* nm = cJSON_CreateObject();
	cJSON_AddNumberToObject(nm, "array_shaped", (double) I->st.near_arr);
	cJSON_AddNumberToObject(nm, "string_shaped", (double) I->st.near_str);
	cJSON_AddItemToObject(o, "near_miss", nm);
	cJSON* bands = cJSON_CreateArray();
	for (int b = 0; b < BANDS; b++)
		cJSON_AddItemToArray(bands, cJSON_CreateNumber((double) r->band[b]));
	cJSON_AddItemToObject(o, "unclaimed_nonzero_mib", bands);
	cJSON* s = cJSON_CreateObject();
	cJSON_AddNumberToObject(s, "validated", (double) I->st.strings);
	cJSON_AddNumberToObject(s, "hashed", (double) I->st.strings_hashed);
	cJSON_AddNumberToObject(s, "hash_match_signed", (double) I->st.hash_match_signed);
	cJSON_AddNumberToObject(s, "hash_match_unsigned", (double) I->st.hash_match_unsigned);
	cJSON_AddNumberToObject(s, "hash_discriminating", (double) I->st.hash_discriminating);
	cJSON_AddItemToObject(o, "strings", s);
	cJSON* t = cJSON_CreateObject();
	cJSON_AddNumberToObject(t, "mixed", (double) I->st.mixed);
	cJSON_AddNumberToObject(t, "mixed_exact", (double) I->st.mixed_exact);
	cJSON_AddNumberToObject(t, "packed", (double) I->st.packed);
	cJSON_AddNumberToObject(t, "uninitialized", (double) I->st.uninit);
	cJSON_AddItemToObject(o, "tables", t);
	cJSON* h = cJSON_CreateObject();
	cJSON_AddNumberToObject(h, "slots", (double) I->st.slots);
	cJSON_AddNumberToObject(h, "slots_match", (double) I->st.slots_match);
	cJSON_AddNumberToObject(h, "chain_links", (double) I->st.next_links);
	cJSON_AddNumberToObject(h, "chain_links_match", (double) I->st.next_match);
	cJSON_AddNumberToObject(h, "reconstructible_bytes", 4.0 * (double) I->st.slots_match);
	cJSON_AddItemToObject(o, "hash_index", h);
	return o;
}

// zend_op on wasm32 is 28 bytes: handler, op1, op2, result, extended_value, lineno, then the opcode
// at 24 and the three operand types at 25 to 27 (zend_compile.h, IS_UNUSED is 0 and IS_CV is 8)
#define OP_SIZE 28
#define OP_MIN_RUN 8
#define OP_LAST 210 // ZEND_VM_LAST_OPCODE
// largest .php file in the pack, vendor/symfony/polyfill-iconv/Resources/charset/from.cp936.php
#define OP_LINE_MAX 21931
// no handler spec gives a result type; RECV writes a CV (zend_compile.c:6827), so CV is allowed
#define OP_RESULT_MASK 0x115

static int op_type_ok(uint16_t mask, uint64_t t) {
	return t <= 8 && ((mask >> t) & 1);
}

static int op_at(const p4_img* I, uint64_t o) {
	if (o + OP_SIZE > I->size) return 0;
	if (I->reg[o] != G_LIVE || I->reg[o + OP_SIZE - 1] != G_LIVE) return 0;
	uint64_t opc = byte_at(I, o + 24);
	if (opc == 0 || opc > OP_LAST) return 0; // zero bytes line up off the grid
	uint64_t line = rd(I, o + 20, 4);
	if (line == 0 || line > OP_LINE_MAX) return 0;
	if (!op_type_ok(p4_op_mask[opc][0], byte_at(I, o + 25))) return 0;
	if (!op_type_ok(p4_op_mask[opc][1], byte_at(I, o + 26))) return 0;
	return op_type_ok(OP_RESULT_MASK, byte_at(I, o + 27));
}

// runs of at least OP_MIN_RUN valid records on 4-byte starts from `from`, inside live payloads
static void ops_scan(p4_img* I, uint64_t from, uint64_t* runs, uint64_t* bytes) {
	*runs = 0;
	*bytes = 0;
	for (uint64_t s = from; s + OP_SIZE * OP_MIN_RUN <= I->size; s += 4) {
		if (I->cls[s] || !op_at(I, s)) continue;
		uint64_t k = 0;
		while (op_at(I, s + k * OP_SIZE)) k++;
		if (k < OP_MIN_RUN) continue;
		if (from == I->base && *runs % OPSAMP_EVERY == 0 && I->nopsamp < OPSAMP_CAP)
			I->opsamp[I->nopsamp++] = (p4_opsamp){s, k};
		(*runs)++;
		claim(I, s, s + k * OP_SIZE, K_OPS);
	}
	for (uint64_t o = from; o < I->size; o++) *bytes += I->cls[o] == K_OPS;
}

// #region live structures

static int ok_arr(const p4_img* I, uint64_t h) {
	p4_arr a;
	return arr_check(I, h, &a) == A_OK;
}

// the class head: kind, name and refcount; the tables and handlers are checked by ok_class
static int ok_class_head(const p4_img* I, uint64_t c) {
	if (!c || c > I->size || I->size - c < CE_BYTES) return 0;
	uint64_t t = byte_at(I, c + CE_TYPE), rc = rd(I, c + CE_REFCOUNT, 4), len, h;
	if (t != P4_CLASS_INTERNAL && t != P4_CLASS_USER) return 0;
	if (rc < 1 || rc > MAX_RC) return 0;
	return str_at(I, rd(I, c + CE_NAME, 4), &len, &h, NULL);
}

// an inline HashTable in a class: a power-of-two size, the uninitialized mask or a mixed mask
static int ok_inline(const p4_img* I, uint64_t h) {
	uint64_t n = rd(I, h + P4_ARR_TSIZE, 4), used = rd(I, h + P4_ARR_NUSED, 4);
	uint64_t nel = rd(I, h + P4_ARR_NELEM, 4), mask = rd(I, h + P4_ARR_MASK, 4);
	if (n < P4_HT_MIN_SIZE || n > P4_HT_MAX_SIZE || (n & (n - 1))) return 0;
	if (used > n || nel > used) return 0;
	return mask == P4_HT_MIN_MASK || mask == (uint64_t) (uint32_t) (0u - (uint32_t) (2 * n));
}

static int ok_class(const p4_img* I, uint64_t c) {
	if (!ok_class_head(I, c)) return 0;
	uint64_t par = rd(I, c + CE_PARENT, 4), dh = rd(I, c + CE_DEFOBJH, 4), info = 0, len, h;
	if (par && !ok_class_head(I, par)) return 0;
	if (!ok_inline(I, c + CE_FTAB) || !ok_inline(I, c + CE_PROPINFO)) return 0;
	if (!ok_inline(I, c + CE_CONST)) return 0;
	if (!dh || dh >= I->base) return 0;
	for (uint64_t k = 0; k < 5; k++)
		if (rd(I, c + CE_FNINDEX + 4 * k, 4) >= MAX_FN_INDEX) return 0;
	if (byte_at(I, c + CE_TYPE) == P4_CLASS_USER) {
		info = rd(I, c + CE_INFO, 4);
		if (info && !str_at(I, info, &len, &h, NULL)) return 0;
	}
	return 1;
}

// a zend_op_array or zend_internal_function header; opcodes must be a run of valid records
static int ok_func(const p4_img* I, uint64_t f) {
	if (f > I->size || I->size - f < IFN_BYTES) return 0;
	uint64_t t = byte_at(I, f + FN_TYPE), name = rd(I, f + FN_NAME, 4), len, h;
	uint64_t scope = rd(I, f + FN_SCOPE, 4);
	if (name && !str_at(I, name, &len, &h, NULL)) return 0;
	if (scope && !ok_class(I, scope)) return 0;
	if (rd(I, f + FN_NUMARGS, 4) > MAX_ARGS) return 0;
	if (t == P4_FUNC_INTERNAL) {
		uint64_t hd = rd(I, f + IFN_HANDLER, 4), md = rd(I, f + IFN_MODULE, 4);
		return hd && hd < MAX_FN_INDEX && (!md || md < I->base);
	}
	if (t != P4_FUNC_USER || I->size - f < FN_OP_BYTES) return 0;
	uint64_t last = rd(I, f + FN_LAST, 4), ops = rd(I, f + FN_OPCODES, 4);
	uint64_t fn = rd(I, f + FN_FILENAME, 4), lit = rd(I, f + FN_LITERALS, 4);
	if (!last || last > MAX_OPS || !ops) return 0;
	for (uint64_t k = 0; k < last; k++)
		if (!op_at(I, ops + k * OP_SIZE)) return 0;
	if (fn && !str_at(I, fn, &len, &h, NULL)) return 0;
	return !lit || lit < I->size;
}

static int ok_object(const p4_img* I, uint64_t o) {
	if (!o || o > I->size || I->size - o < OBJ_PROPTAB) return 0;
	uint64_t rc = rd(I, o + P4_REF_REFCOUNT, 4), ti = rd(I, o + P4_REF_TYPE_INFO, 4);
	uint64_t hd = rd(I, o + OBJ_HANDLE, 4), ce = rd(I, o + OBJ_CE, 4);
	uint64_t dh = rd(I, o + OBJ_HANDLERS, 4);
	uint64_t props = rd(I, o + OBJ_PROPS, 4);
	if (rc < 1 || rc > MAX_RC) return 0;
	if ((ti & P4_GC_TYPE_MASK) != P4_IS_OBJECT) return 0;
	if (ti & ~(uint64_t) (P4_GC_TYPE_MASK | P4_GC_FLAGS_MASK)) return 0;
	if (!hd || hd >= MAX_HANDLE) return 0;
	if (!ce || !ok_class(I, ce)) return 0;
	if (!dh || dh >= I->base) return 0;
	if (props && !ok_arr(I, props)) return 0;
	uint64_t n = rd(I, ce + CE_NDPROP, 4);
	if (n > MAX_PROPS || I->size - o < OBJ_PROPTAB + 16 * n) return 0;
	for (uint64_t k = 0; k < n; k++)
		if (byte_at(I, o + OBJ_PROPTAB + 16 * k + P4_ZVAL_TYPE) > P4_IS_MAX_TYPE) return 0;
	return 1;
}

// a zend_reference: a zval of a plain type, with the checked pointer for string, array and object
static int ok_ref(const p4_img* I, uint64_t r) {
	if (r > I->size || I->size - r < REF_BYTES) return 0;
	uint64_t rc = rd(I, r + P4_REF_REFCOUNT, 4), ti = rd(I, r + P4_REF_TYPE_INFO, 4);
	if (rc < 1 || rc > MAX_RC) return 0;
	if ((ti & P4_GC_TYPE_MASK) != P4_IS_REFERENCE) return 0;
	if (ti & ~(uint64_t) (P4_GC_TYPE_MASK | P4_GC_FLAGS_MASK)) return 0;
	uint64_t t = byte_at(I, r + REF_VAL + P4_ZVAL_TYPE), v = rd(I, r + REF_VAL, 4);
	uint64_t src = rd(I, r + REF_SOURCES, 4), len, h;
	if (t > 9) return 0; // no reference, constant ast, callable or iterable inside a reference
	if (t == P4_IS_STRING && !str_at(I, v, &len, &h, NULL)) return 0;
	if (t == P4_IS_ARRAY && !ok_arr(I, v)) return 0;
	if (t == P4_IS_OBJECT && !ok_object(I, v)) return 0;
	return !src || (src >= I->base && src < I->size);
}

static int page_shape(const p4_img* I, uint64_t p) {
	if (p > I->size || I->size - p < VM_HDR) return 0;
	uint64_t top = rd(I, p + VM_TOP, 4), end = rd(I, p + VM_END, 4);
	if (end <= p || end > I->size || end - p < VM_PAGE || (end - p) % VM_PAGE) return 0;
	return top >= p + VM_HDR && top <= end && (top - (p + VM_HDR)) % 16 == 0;
}

static int ok_page(const p4_img* I, uint64_t p) {
	uint64_t prev = rd(I, p + VM_PREV, 4);
	return page_shape(I, p) && (!prev || page_shape(I, prev));
}

// a frame in the slots [lo, hi) of a page; the caller scans on the 16-byte slot grid
static int ok_frame(const p4_img* I, uint64_t f, uint64_t lo, uint64_t hi) {
	if (f < lo || hi < f || hi - f < FR_BYTES) return 0;
	if (!op_at(I, rd(I, f + FR_OPLINE, 4))) return 0;
	uint64_t call = rd(I, f + FR_CALL, 4), prev = rd(I, f + FR_PREV, 4);
	uint64_t rv = rd(I, f + FR_RETVAL, 4);
	if (call && !(call >= lo && call < hi && (call - lo) % 16 == 0)) return 0;
	if (prev && !(prev >= lo && prev < hi && (prev - lo) % 16 == 0)) return 0;
	if (rv && (rv < I->base || rv >= I->size)) return 0;
	if (!ok_func(I, rd(I, f + FR_FUNC, 4))) return 0;
	uint64_t tt = rd(I, f + FR_THIS + P4_ZVAL_TYPE, 4) & 0xffff;
	if (tt != 0 && tt != P4_THIS_OBJECT) return 0;
	if (tt && !ok_object(I, rd(I, f + FR_THIS, 4))) return 0;
	uint64_t st = rd(I, f + FR_SYMTAB, 4), ex = rd(I, f + FR_EXTRA, 4), rtc = rd(I, f + FR_RTC, 4);
	if (st && !ok_arr(I, st)) return 0;
	if (ex && !ok_arr(I, ex)) return 0;
	return !rtc || (rtc >= I->base && rtc < I->size);
}

// a zval slot: a nonzero type up to IS_ALIAS_PTR, flag bits 0 to 3, zero bytes after them
static int zval_ok(const p4_img* I, uint64_t z) {
	uint64_t t = byte_at(I, z + P4_ZVAL_TYPE);
	return t && t <= P4_IS_MAX_TYPE && byte_at(I, z + P4_ZVAL_TYPE + 1) <= 3 &&
		   !byte_at(I, z + P4_ZVAL_TYPE + 2) && !byte_at(I, z + P4_ZVAL_TYPE + 3);
}

// claims each structure that validates at an 8-byte start; a page also claims its frames and slots
static void recognize_structs(p4_img* I) {
	for (uint64_t p = I->base; p < I->size; p += 8) {
		if (I->cls[p] || !may_claim(I, p)) continue;
		if (ok_class(I, p)) {
			claim(I, p, p + CE_BYTES, K_CLASS);
			I->st.rec[R_CLASS]++;
		}
		else if (ok_func(I, p)) {
			uint64_t n = byte_at(I, p + FN_TYPE) == P4_FUNC_USER ? FN_OP_BYTES : IFN_BYTES;
			claim(I, p, p + n, K_FUNC);
			I->st.rec[R_FUNC]++;
		}
		else if (ok_object(I, p)) {
			uint64_t n = rd(I, rd(I, p + OBJ_CE, 4) + CE_NDPROP, 4);
			claim(I, p, p + OBJ_PROPTAB + 16 * (n ? n : 1), K_OBJECT);
			I->st.rec[R_OBJECT]++;
		}
		else if (ok_ref(I, p)) {
			claim(I, p, p + REF_BYTES, K_REF);
			I->st.rec[R_REF]++;
		}
		else if (ok_page(I, p)) {
			uint64_t top = rd(I, p + VM_TOP, 4), lo = p + VM_HDR;
			claim(I, p, lo, K_VMSTACK);
			I->st.rec[R_PAGE]++;
			for (uint64_t f = lo; f < top; f += 16) {
				if (I->cls[f]) continue;
				if (ok_frame(I, f, lo, top)) {
					claim(I, f, f + FR_BYTES, K_FRAME);
					I->st.rec[R_FRAME]++;
				}
				else if (zval_ok(I, f)) {
					claim(I, f, f + 16, K_VMSTACK);
					I->st.rec[R_ZVAL]++;
				}
			}
		}
	}
}

// the recognizers 2 bytes off the 8-byte grid, and frames 2 bytes off each page's slot grid
static void control_structs(p4_img* I) {
	for (uint64_t p = I->base + 2; p < I->size; p += 8) {
		I->st.ctrl[R_CLASS] += ok_class(I, p);
		I->st.ctrl[R_FUNC] += ok_func(I, p);
		I->st.ctrl[R_OBJECT] += ok_object(I, p);
		I->st.ctrl[R_REF] += ok_ref(I, p);
		I->st.ctrl[R_PAGE] += ok_page(I, p);
	}
	for (uint64_t p = I->base; p < I->size; p += 8) {
		if (!ok_page(I, p)) continue;
		uint64_t top = rd(I, p + VM_TOP, 4), lo = p + VM_HDR;
		for (uint64_t f = lo + 2; f < top; f += 16) I->st.ctrl[R_FRAME] += ok_frame(I, f, lo, top);
	}
}

// a chunk is text when at least TEXT_MIN_PCT of its bytes are printable ASCII or well-formed UTF-8
static int text_block(const p4_img* I, uint64_t a, uint64_t b) {
	if (b > I->size) b = I->size;
	if (a >= b) return 0;
	uint64_t text = 0;
	for (uint64_t o = a; o < b;) {
		uint64_t c = byte_at(I, o);
		uint64_t n = c < 0x80                 ? 1
					 : c >= 0xc2 && c <= 0xdf ? 2
					 : c >= 0xe0 && c <= 0xef ? 3
					 : c >= 0xf0 && c <= 0xf4 ? 4
											  : 0;
		if (!n || o + n > b) {
			o++;
			continue;
		}
		if (n == 1) {
			if (c == '\t' || c == '\n' || c == '\r' || (c >= 0x20 && c <= 0x7e)) text++;
			o++;
			continue;
		}
		uint64_t k = 1;
		while (k < n && (byte_at(I, o + k) & 0xc0) == 0x80) k++;
		if (k == n) {
			text += n;
			o += n;
		}
		else {
			o += k;
		}
	}
	return text * 100 >= (b - a) * TEXT_MIN_PCT;
}

// the text heuristic runs last: it claims only the unclaimed bytes of a live chunk that is text
static void recognize_text(p4_img* I, const dm_alloc_map* M) {
	for (size_t i = 0; i < M->nblocks; i++) {
		uint64_t a = M->blocks[i][0], b = M->blocks[i][1];
		if (a < I->base || a >= b || b > I->size) continue;
		if (!text_block(I, a, b)) continue;
		claim(I, a, b, K_TEXT);
		I->st.rec[R_TEXT]++;
	}
}

// #endregion

// live denominator (nonzero live payload bytes) and the Zend classes among them
static void live_sums(const p4_regions* R, uint64_t* nz, uint64_t* expl) {
	*nz = 0;
	*expl = 0;
	for (int c = K_NONE; c < K_COUNT; c++) {
		if (c == K_STATIC) continue;
		*nz += R->nz[G_LIVE][c];
		if (typed(c)) *expl += R->nz[G_LIVE][c];
	}
}

static void account_live(const p4_img* I, p4_regions* R) {
	for (uint64_t pg = 0; pg * DM_PAGE < I->size; pg++) {
		const uint8_t* P = dm_mem_page(I->m, (uint32_t) pg);
		for (uint64_t k = 0; k < DM_PAGE; k++) {
			uint64_t off = pg * DM_PAGE + k;
			if (off >= I->size) break;
			int g = I->reg[off], c = g == G_STATIC ? K_STATIC : I->cls[off];
			R->tot[g][c]++;
			if (P && P[k]) R->nz[g][c]++;
		}
	}
}

// lowercase hex of n image bytes at off; the caller frees it
static char* hex_of(const p4_img* I, uint64_t off, uint64_t n) {
	char* s = malloc(2 * n + 1);
	if (!s) return NULL;
	for (uint64_t i = 0; i < n; i++) snprintf(s + 2 * i, 3, "%02x", byte_at(I, off + i));
	return s;
}

static cJSON* fail_json(const p4_img* I, int g) {
	cJSON* o = cJSON_CreateObject();
	for (int a = A_OK + 1; a < A_COUNT; a++) {
		uint64_t k = I->st.fail_arr[g][a];
		if (k) cJSON_AddNumberToObject(o, a_name[a], (double) k);
	}
	return o;
}

// the type byte of the zval a constant operand names (opline + offset, RT_CONSTANT); -1 if not one
static int64_t lit_type(const p4_img* I, uint64_t o, uint64_t tyoff, uint64_t opoff) {
	if (byte_at(I, o + tyoff) != 1) return -1;
	int64_t z = (int64_t) o + (int32_t) rd(I, o + opoff, 4);
	if (z < 0 || (uint64_t) z >= I->size) return -2;
	return byte_at(I, (uint64_t) z + P4_ZVAL_TYPE);
}

static cJSON* op_json(const p4_img* I, uint64_t o) {
	cJSON* e = cJSON_CreateObject();
	cJSON_AddNumberToObject(e, "handler", (double) rd(I, o, 4));
	cJSON_AddNumberToObject(e, "op1", (double) (int32_t) rd(I, o + 4, 4));
	cJSON_AddNumberToObject(e, "op2", (double) (int32_t) rd(I, o + 8, 4));
	cJSON_AddNumberToObject(e, "result", (double) (int32_t) rd(I, o + 12, 4));
	cJSON_AddNumberToObject(e, "ext", (double) rd(I, o + 16, 4));
	cJSON_AddNumberToObject(e, "lineno", (double) rd(I, o + 20, 4));
	cJSON_AddNumberToObject(e, "opcode", (double) byte_at(I, o + 24));
	cJSON_AddNumberToObject(e, "op1_type", (double) byte_at(I, o + 25));
	cJSON_AddNumberToObject(e, "op2_type", (double) byte_at(I, o + 26));
	cJSON_AddNumberToObject(e, "result_type", (double) byte_at(I, o + 27));
	cJSON_AddNumberToObject(e, "op1_literal_type", (double) lit_type(I, o, 25, 4));
	cJSON_AddNumberToObject(e, "op2_literal_type", (double) lit_type(I, o, 26, 8));
	return e;
}

// every recognizer that claims bytes of an image's live payloads, in the order the census uses
static void live_classes(p4_img* I, const dm_alloc_map* M) {
	paint(I, M);
	census(I);
	ops_scan(I, I->base, &I->st.op_runs, &I->st.op_bytes);
	recognize_structs(I);
	recognize_text(I, M);
}

// the malloc_state fields at addr; present stays 0 when the state would run past the image
static void ms_read(const p4_img* I, uint64_t addr, p4_mstate* ms) {
	memset(ms, 0, sizeof *ms);
	if (addr + MS_BYTES > I->size) return;
	ms->present = 1;
	ms->addr = addr;
	ms->topsize = rd(I, addr + MS_TOPSIZE, 4);
	ms->footprint = rd(I, addr + MS_FOOTPRINT, 4);
	ms->max_footprint = rd(I, addr + MS_MAX_FOOTPRINT, 4);
	ms->seg_base = rd(I, addr + MS_SEG, 4);
	ms->seg_size = rd(I, addr + MS_SEG + 4, 4);
}

// the manifest beside a .mem snapshot; 1 when one is valid, 0 when none is recorded
static int snap_hint(const char* snap, dm_alloc_hint* h) {
	size_t n = strlen(snap);
	if (n < 4 || strcmp(snap + n - 4, ".mem") != 0) return 0;
	char p[4096];
	snprintf(p, sizeof p, "%.*s.manifest.json", (int) (n - 4), snap);
	dm_error e = {0};
	return dm_manifest_file(p, h, &e) == 1;
}

// one image in live mode: the live payloads' classes, then each region and the audit by region
static cJSON* live_row(
	const p4_img* I, const p4_regions* R, const dm_alloc_map* M, const p4_mstate* ms,
	const char* chain, const char* file
) {
	cJSON *o = cJSON_CreateObject(), *lv = cJSON_CreateObject(), *cls = cJSON_CreateObject();
	uint64_t live_nz, expl;
	live_sums(R, &live_nz, &expl);
	for (int c = K_NONE; c < K_COUNT; c++) {
		if (c == K_STATIC) continue;
		cJSON_AddNumberToObject(cls, k_name[c], (double) R->nz[G_LIVE][c]);
	}
	cJSON_AddNumberToObject(lv, "payload_bytes", (double) M->live_bytes);
	cJSON_AddNumberToObject(lv, "nonzero", (double) live_nz);
	cJSON_AddNumberToObject(lv, "explained_nonzero", (double) expl);
	if (live_nz)
		cJSON_AddNumberToObject(lv, "d14_share", (double) expl / (double) live_nz);
	else
		cJSON_AddNullToObject(lv, "d14_share");
	uint64_t txt = R->nz[G_LIVE][K_TEXT];
	cJSON_AddNumberToObject(lv, "text_heuristic_nonzero", (double) txt);
	if (live_nz)
		cJSON_AddNumberToObject(
			lv, "d14_share_with_text", (double) (expl + txt) / (double) live_nz
		);
	else
		cJSON_AddNullToObject(lv, "d14_share_with_text");
	cJSON_AddItemToObject(lv, "classes", cls);
	cJSON* ops = cJSON_CreateObject();
	cJSON_AddNumberToObject(ops, "runs", (double) I->st.op_runs);
	cJSON_AddNumberToObject(ops, "bytes", (double) I->st.op_bytes);
	cJSON_AddNumberToObject(ops, "control_runs", (double) I->st.ctrl_runs);
	cJSON_AddNumberToObject(ops, "control_bytes", (double) I->st.ctrl_bytes);
	cJSON_AddItemToObject(lv, "op_scan", ops);
	static const char* const rnames[R_COUNT] = {"class_entry", "function",      "object",
												"reference",   "vm_stack",      "frame",
												"zval_slot",   "text_heuristic"};
	cJSON* rc = cJSON_CreateObject();
	for (int r = 0; r < R_COUNT; r++) {
		cJSON* e = cJSON_CreateObject();
		cJSON_AddNumberToObject(e, "hits", (double) I->st.rec[r]);
		if (r < R_ZVAL) cJSON_AddNumberToObject(e, "control", (double) I->st.ctrl[r]);
		cJSON_AddItemToObject(rc, rnames[r], e);
	}
	cJSON_AddItemToObject(lv, "recognizers", rc);

	cJSON_AddStringToObject(o, "chain", chain);
	cJSON_AddStringToObject(o, "image", file);
	cJSON_AddStringToObject(o, "family", M->family);
	cJSON_AddStringToObject(o, "map_mode", M->mode);
	cJSON_AddNumberToObject(o, "confidence", M->confidence);
	cJSON_AddNumberToObject(o, "dead_bytes", (double) M->dead_bytes);
	cJSON_AddNumberToObject(o, "bytes", (double) I->size);
	cJSON_AddNumberToObject(o, "data_extent", (double) I->base);
	cJSON_AddNumberToObject(o, "chain_start", (double) M->heap_base_used);
	cJSON_AddItemToObject(o, "live", lv);

	cJSON* al = cJSON_CreateObject();
	cJSON_AddNumberToObject(al, "top_bytes", (double) M->top_bytes);
	cJSON_AddNumberToObject(al, "trailing_free", (double) M->trailing_free);
	cJSON_AddNumberToObject(al, "meta_bytes", (double) M->meta_bytes);
	if (ms->present) {
		cJSON* mj = cJSON_CreateObject();
		cJSON_AddNumberToObject(mj, "address", (double) ms->addr);
		cJSON_AddNumberToObject(mj, "topsize", (double) ms->topsize);
		cJSON_AddNumberToObject(mj, "footprint", (double) ms->footprint);
		cJSON_AddNumberToObject(mj, "max_footprint", (double) ms->max_footprint);
		cJSON_AddNumberToObject(mj, "seg_base", (double) ms->seg_base);
		cJSON_AddNumberToObject(mj, "seg_size", (double) ms->seg_size);
		cJSON_AddItemToObject(al, "mstate", mj);
	}
	else
		cJSON_AddNullToObject(al, "mstate");
	cJSON_AddItemToObject(o, "allocator", al);

	cJSON* rg = cJSON_CreateObject();
	for (int g = 0; g < G_COUNT; g++) {
		cJSON* e = cJSON_CreateObject();
		uint64_t tot = 0, nz = 0, ex = 0, fa = 0;
		for (int c = K_NONE; c < K_COUNT; c++) {
			tot += R->tot[g][c];
			nz += R->nz[g][c];
			if (typed(c)) ex += R->nz[g][c];
		}
		for (int a = A_OK + 1; a < A_COUNT; a++) fa += I->st.fail_arr[g][a];
		cJSON_AddNumberToObject(e, "bytes", (double) tot);
		cJSON_AddNumberToObject(e, "nonzero", (double) nz);
		cJSON_AddNumberToObject(e, "explained", (double) ex);
		cJSON_AddNumberToObject(e, "array_fail", (double) fa);
		cJSON_AddNumberToObject(e, "string_fail", (double) I->st.fail_str[g]);
		cJSON_AddNumberToObject(e, "tables_valid", (double) I->st.valid_arr[g]);
		cJSON_AddNumberToObject(e, "tables_inexact", (double) I->st.inexact[g]);
		cJSON_AddItemToObject(e, "array_fail_by_check", fail_json(I, g));
		cJSON_AddItemToObject(rg, g_name[g], e);
	}
	cJSON_AddItemToObject(o, "regions", rg);

	cJSON* ex = cJSON_CreateArray();
	for (size_t i = 0; i < I->ninex; i++) {
		const p4_inex* t = &I->inex[i];
		cJSON* e = cJSON_CreateObject();
		cJSON_AddNumberToObject(e, "addr", (double) t->addr);
		cJSON_AddStringToObject(e, "region", g_name[t->g]);
		cJSON_AddNumberToObject(e, "n", (double) t->n);
		cJSON_AddNumberToObject(e, "used", (double) t->used);
		cJSON_AddNumberToObject(e, "bad_slots", (double) t->bad_slots);
		cJSON_AddNumberToObject(e, "bad_links", (double) t->bad_links);
		char *hd = hex_of(I, t->addr, P4_ARR_SIZE), *ix = hex_of(I, t->data - 8 * t->n, 8 * t->n),
			 *bk = hex_of(I, t->data, P4_BKT_SIZE * t->used);
		cJSON_AddStringToObject(e, "header", hd ? hd : "");
		cJSON_AddStringToObject(e, "index", ix ? ix : "");
		cJSON_AddStringToObject(e, "buckets", bk ? bk : "");
		free(hd);
		free(ix);
		free(bk);
		cJSON_AddItemToArray(ex, e);
	}
	cJSON_AddItemToObject(o, "inexact_tables", ex);

	cJSON* osm = cJSON_CreateArray();
	for (int s = 0; s < I->nopsamp; s++) {
		cJSON *e = cJSON_CreateObject(), *recs = cJSON_CreateArray();
		uint64_t k = I->opsamp[s].n < OPSAMP_RECS ? I->opsamp[s].n : OPSAMP_RECS;
		cJSON_AddNumberToObject(e, "addr", (double) I->opsamp[s].at);
		cJSON_AddNumberToObject(e, "records", (double) I->opsamp[s].n);
		for (uint64_t j = 0; j < k; j++)
			cJSON_AddItemToArray(recs, op_json(I, I->opsamp[s].at + j * OP_SIZE));
		cJSON_AddItemToObject(e, "first", recs);
		cJSON_AddItemToArray(osm, e);
	}
	cJSON_AddItemToObject(o, "op_samples", osm);

	cJSON* smp = cJSON_CreateArray();
	for (int a = A_OK + 1; a < A_COUNT; a++) {
		for (int k = 0; k < I->nsamp[a]; k++) {
			cJSON* e = cJSON_CreateObject();
			char* hd = hex_of(I, I->samp[a][k], P4_ARR_SIZE);
			cJSON_AddStringToObject(e, "check", a_name[a]);
			cJSON_AddNumberToObject(e, "addr", (double) I->samp[a][k]);
			cJSON_AddStringToObject(e, "header", hd ? hd : "");
			free(hd);
			uint64_t bad = I->samp_bad[a][k];
			if (bad) {
				char* bh = hex_of(I, bad, P4_BKT_SIZE);
				cJSON_AddNumberToObject(e, "bad", (double) bad);
				cJSON_AddStringToObject(e, "bad_bucket", bh ? bh : "");
				free(bh);
				uint64_t key = rd(I, bad + P4_BKT_KEY, 4);
				if (a == A_KEY && key && key + 56 <= I->size) {
					char* kh = hex_of(I, key, 56);
					cJSON_AddNumberToObject(e, "key", (double) key);
					cJSON_AddStringToObject(e, "key_string", kh ? kh : "");
					free(kh);
				}
			}
			cJSON_AddItemToArray(smp, e);
		}
	}
	cJSON_AddItemToObject(o, "array_fail_samples", smp);
	return o;
}

static cJSON* skipped_row(const char* chain, const char* file, const dm_alloc_map* M) {
	cJSON* o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "chain", chain);
	cJSON_AddStringToObject(o, "image", file);
	cJSON_AddStringToObject(o, "skipped", "no dlmalloc map");
	cJSON_AddStringToObject(o, "family", M->family);
	cJSON_AddStringToObject(o, "map_mode", M->mode);
	return o;
}

// #endregion

static int list_mem(const char* dir, char*** names, int* n) {
	DIR* d = opendir(dir);
	if (!d) return -1;
	int cap = 0;
	*names = NULL;
	*n = 0;
	struct dirent* de;
	while ((de = readdir(d))) {
		size_t l = strlen(de->d_name);
		if (l < 5 || strcmp(de->d_name + l - 4, ".mem") != 0) continue;
		if (*n == cap) {
			cap = cap ? cap * 2 : 16;
			*names = realloc(*names, cap * sizeof **names);
			if (!*names) {
				closedir(d);
				return -1;
			}
		}
		(*names)[(*n)++] = strdup(de->d_name);
	}
	closedir(d);
	return 0;
}

static int cmp_str(const void* a, const void* b) {
	return strcmp(*(char* const*) a, *(char* const*) b);
}

static int census_main(
	int nd, char** dirs, const char* module, const char* out, int signed_char, int live
) {
	dm_buf mod = {0};
	dm_error err;
	dm_static* st = NULL;
	if (dm_read_file(module, &mod, 64u << 20, &err) || dm_static_analyze(mod.p, mod.n, &st, &err)) {
		fprintf(stderr, "p4 zendcensus: module %s: %s\n", module, err.msg);
		dm_buf_free(&mod);
		return 1;
	}
	uint64_t base = (uint64_t) dm_init_extent(st) * DM_PAGE;
	cJSON *root = cJSON_CreateObject(), *images = cJSON_CreateArray();
	cJSON* mj = cJSON_CreateObject();
	cJSON_AddStringToObject(mj, "path", module);
	cJSON_AddNumberToObject(mj, "bytes", (double) mod.n);
	cJSON_AddNumberToObject(mj, "data_extent", (double) base);
	cJSON_AddItemToObject(root, "module", mj);
	cJSON_AddStringToObject(root, "hash_mode", signed_char ? "signed" : "unsigned");
	if (live) {
		cJSON_AddStringToObject(root, "mode", "live");
		cJSON_AddStringToObject(
			root, "regime",
			"live: dlmalloc payloads from the allocator recognizer; claims stay inside live "
			"payloads; the denominator is nonzero live payload bytes"
		);
	}
	else {
		cJSON_AddStringToObject(
			root, "regime",
			"structural: 8-aligned offsets above the module data extent; freed blocks are not "
			"excluded"
		);
	}
	int rc = 0;
	for (int d = 0; d < nd && rc == 0; d++) {
		char** names;
		int n;
		if (list_mem(dirs[d], &names, &n)) {
			fprintf(stderr, "p4 zendcensus: cannot list %s\n", dirs[d]);
			rc = 1;
			break;
		}
		qsort(names, n, sizeof *names, cmp_str);
		const char* chain = strrchr(dirs[d], '/') ? strrchr(dirs[d], '/') + 1 : dirs[d];
		for (int i = 0; i < n; i++) {
			char path[4096];
			snprintf(path, sizeof path, "%s/%s", dirs[d], names[i]);
			dm_mem m;
			if (dm_raw_image_load(path, &m, &err)) {
				fprintf(stderr, "p4 zendcensus: %s\n", err.msg);
				rc = 1;
				break;
			}
			p4_img I = {
				.m = &m,
				.size = m.size,
				.base = base < m.size ? base : m.size,
				.signed_char = signed_char
			};
			I.cls = calloc(m.size ? m.size : 1, 1);
			dm_alloc_map M;
			memset(&M, 0, sizeof M);
			int skip = 0;
			if (live && I.cls) {
				dm_error me = {0};
				int rec = dm_alloc_recognize_snapshot(path, &m, st, &M, &me);
				if (rec || strcmp(M.family, "dlmalloc"))
					skip = 1;
				else
					I.reg = calloc(m.size ? m.size : 1, 1);
			}
			if (!I.cls || (live && !skip && !I.reg)) {
				free(I.cls);
				free(I.reg);
				dm_alloc_map_free(&M);
				dm_mem_free(&m);
				rc = 1;
				break;
			}
			if (skip) {
				cJSON_AddItemToArray(images, skipped_row(chain, names[i], &M));
				printf(
					"%s/%s: skipped, no dlmalloc map (family %s, mode %s)\n", chain, names[i],
					M.family, M.mode
				);
			}
			else if (live) {
				live_classes(&I, &M);
				// control: the same scan 2 bytes off the 4-byte grid, on a fresh class map
				p4_img C = I;
				C.cls = calloc(m.size ? m.size : 1, 1);
				if (C.cls) {
					ops_scan(&C, I.base + 2, &I.st.ctrl_runs, &I.st.ctrl_bytes);
					free(C.cls);
				}
				control_structs(&I);
				p4_regions R;
				memset(&R, 0, sizeof R);
				account_live(&I, &R);
				p4_mstate ms;
				dm_alloc_hint hint;
				if (snap_hint(path, &hint) && hint.has_mstate)
					ms_read(&I, hint.mstate, &ms);
				else
					memset(&ms, 0, sizeof ms);
				cJSON_AddItemToArray(images, live_row(&I, &R, &M, &ms, chain, names[i]));
				uint64_t live_nz, expl;
				live_sums(&R, &live_nz, &expl);
				printf(
					"%s/%s: live nonzero %llu, explained %llu, D14 share %.4f\n", chain, names[i],
					(unsigned long long) live_nz, (unsigned long long) expl,
					live_nz ? (double) expl / (double) live_nz : 0.0
				);
			}
			else {
				census(&I);
				p4_row r = {.chain = chain, .file = names[i]};
				account(&I, &r);
				cJSON_AddItemToArray(images, row_json(&I, &r));
				uint64_t heap_nz = 0, expl_nz = 0;
				for (int c = K_NONE; c < K_COUNT; c++) {
					if (c != K_STATIC) heap_nz += r.nz[c];
					if (c >= K_STR_HEAD) expl_nz += r.nz[c];
				}
				printf(
					"%s/%s: explained %llu of %llu nonzero heap bytes, hash slots %llu of %llu\n",
					chain, names[i], (unsigned long long) expl_nz, (unsigned long long) heap_nz,
					(unsigned long long) I.st.slots_match, (unsigned long long) I.st.slots
				);
			}
			dm_alloc_map_free(&M);
			free(I.inex);
			free(I.reg);
			free(I.cls);
			dm_mem_free(&m);
		}
		for (int i = 0; i < n; i++) free(names[i]);
		free(names);
	}
	if (rc == 0) {
		cJSON_AddItemToObject(root, "images", images);
		char* txt = cJSON_Print(root);
		FILE* f = txt ? fopen(out, "w") : NULL;
		if (!f)
			rc = 1;
		else {
			fputs(txt, f);
			fputc('\n', f);
			fclose(f);
		}
		free(txt);
	}
	cJSON_Delete(root);
	dm_static_free(st);
	dm_buf_free(&mod);
	return rc;
}

// #region unknown ranking

#define RK_EX 3
#define RK_HEX 65 // 32 payload bytes as hex, with the nul
#define RK_ZSTD_LEVEL 19
#define RK_TEXT_ROWS 30
#define RK_REGIME                                                                                  \
	"live-byte-exact: zstd-19 of the stream of live payload bytes (freed and "                     \
	"metadata bytes excluded); the unknown class is the bytes no recognizer claims (typed or "     \
	"text); a cluster's retained bytes are the encoded size with its unknown bytes zeroed"

#define LG_MAGIC 0x4c574643u
#define LG_HDR 16u
#define LG_REC 20u
#define LG_FREE 2u
#define LG_REALLOC_OUT 3u
#define LG_UNSUPPORTED 9u

typedef struct {
	uint32_t kind, requested, epoch;
} lg_ev;

typedef struct {
	uint32_t addr, kind, requested, epoch;
	uint8_t state; // 0 never used, 1 live, 2 freed (kept so probe chains stay intact)
} lg_slot;

typedef struct {
	lg_slot* t;
	size_t mask;
} lg_map;

static size_t lg_home(uint32_t addr, size_t mask) {
	return (size_t) (((uint64_t) addr * 0x9E3779B97F4A7C15ull) >> 32) & mask;
}

static const lg_slot* lg_live(const lg_map* L, uint32_t addr) {
	for (size_t h = lg_home(addr, L->mask), k = 0; k <= L->mask; k++, h = (h + 1) & L->mask) {
		const lg_slot* s = &L->t[h];
		if (s->state == 0) return NULL;
		if (s->state == 1 && s->addr == addr) return s;
	}
	return NULL;
}

static uint32_t le32_at(const uint8_t* p) {
	return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

// the live allocations after the first upto events of a ledger; NULL on out of memory
static lg_map* lg_build(const uint8_t* recs, uint32_t upto) {
	lg_map* L = calloc(1, sizeof *L);
	if (!L) return NULL;
	size_t cap = 16;
	while (cap < 2 * (size_t) upto + 16) cap <<= 1;
	L->t = calloc(cap, sizeof *L->t);
	if (!L->t) {
		free(L);
		return NULL;
	}
	L->mask = cap - 1;
	for (uint32_t i = 0; recs && i < upto; i++) {
		const uint8_t* r = recs + (size_t) i * LG_REC;
		uint32_t kind = le32_at(r), addr = le32_at(r + 4);
		if (kind == LG_FREE || kind == LG_REALLOC_OUT) {
			size_t h = lg_home(addr, L->mask);
			for (size_t k = 0; k <= L->mask; k++, h = (h + 1) & L->mask) {
				lg_slot* s = &L->t[h];
				if (s->state == 0) break;
				if (s->state == 1 && s->addr == addr) {
					s->state = 2;
					break;
				}
			}
			continue;
		}
		if (kind == LG_UNSUPPORTED) continue;
		lg_slot* s = (lg_slot*) lg_live(L, addr);
		if (!s) {
			size_t h = lg_home(addr, L->mask);
			while (L->t[h].state == 1) h = (h + 1) & L->mask;
			s = &L->t[h];
		}
		s->addr = addr;
		s->kind = kind;
		s->requested = le32_at(r + 8);
		s->epoch = le32_at(r + 16);
		s->state = 1;
	}
	return L;
}

static int lg_find(const lg_map* L, uint64_t addr, lg_ev* e) {
	if (addr > UINT32_MAX) return 0;
	const lg_slot* s = lg_live(L, (uint32_t) addr);
	if (!s) return 0;
	e->kind = s->kind;
	e->requested = s->requested;
	e->epoch = s->epoch;
	return 1;
}

static void lg_free(lg_map* L) {
	if (!L) return;
	free(L->t);
	free(L);
}

// usable sizes up to 256 bytes are their own class; larger ones round up to a power of two
static uint64_t usable_class(uint64_t u) {
	if (u <= 256) return u;
	uint64_t c = 512;
	while (c < u) c <<= 1;
	return c;
}

// one 8-byte word as a letter: 0 zero, i small integer, h heap pointer, s static pointer, o other
static char word_letter(const p4_img* I, uint64_t w, uint64_t lo, uint64_t hi) {
	uint64_t v = rd(I, w, 8);
	if (!v) return '0';
	if (v < 65536) return 'i';
	if (v >= lo && v < hi) return 'h';
	if (v < I->base) return 's';
	return 'o';
}

// the first four words of a payload; words past its usable size are '-'
static void shape_of(
	const p4_img* I, uint64_t a, uint64_t usable, uint64_t lo, uint64_t hi, char sh[5]
) {
	for (int w = 0; w < 4; w++)
		sh[w] = 8 * (uint64_t) w < usable ? word_letter(I, a + 8 * (uint64_t) w, lo, hi) : '-';
	sh[4] = 0;
}

// a zend_refcounted_h with a live refcount and a string, array or object GC type
static int zend_like(const p4_img* I, uint64_t a, uint64_t n) {
	if (n < 8) return 0;
	uint64_t rc = rd(I, a, 4), ti = rd(I, a + 4, 4) & 0xf;
	return rc >= 1 && rc <= MAX_RC &&
		   (ti == P4_IS_STRING || ti == P4_IS_ARRAY || ti == P4_IS_OBJECT);
}

typedef struct {
	int kind;        // ledger kind of the allocating event, -1 when the ledger has none
	uint64_t usable; // usable size class
	char shape[5];
} rk_key;

typedef struct {
	const char* img; // the image an example came from; set when merged
	uint64_t addr, size;
	char hex[RK_HEX];
} rk_ex;

typedef struct {
	size_t blk;    // index into the image's blocks
	uint64_t a, b; // an unknown run, [a, b), inside that block
} rk_run;

typedef struct {
	rk_key key;
	uint64_t images, blocks, raw, nonzero, requested, in_request, zend_like;
	uint64_t measured; // images on which the cluster was measured
	uint64_t e0;       // encoded bytes of the live-byte image, summed over measured images
	int64_t retained;  // encoded bytes the cluster costs, summed over measured images
	rk_run* runs;      // per image only
	size_t nruns, capruns, nex;
	rk_ex ex[RK_EX];
} rk_cluster;

typedef struct {
	rk_cluster* c;
	size_t n, cap;
} rk_set;

typedef struct {
	uint64_t live, unknown, unknown_nz, e0;
	size_t clusters, measured;
} rk_img;

static int rk_cmp_key(const rk_key* a, const rk_key* b) {
	if (a->kind != b->kind) return a->kind < b->kind ? -1 : 1;
	if (a->usable != b->usable) return a->usable < b->usable ? -1 : 1;
	return strcmp(a->shape, b->shape);
}

// the cluster for k in S, added when new; NULL when out of memory
static rk_cluster* rk_get(rk_set* S, const rk_key* k) {
	for (size_t i = 0; i < S->n; i++) {
		if (rk_cmp_key(&S->c[i].key, k) == 0) return &S->c[i];
	}
	if (S->n == S->cap) {
		size_t nc = S->cap ? S->cap * 2 : 64;
		rk_cluster* nr = realloc(S->c, nc * sizeof *nr);
		if (!nr) return NULL;
		S->c = nr;
		S->cap = nc;
	}
	rk_cluster* c = &S->c[S->n++];
	memset(c, 0, sizeof *c);
	c->key = *k;
	return c;
}

static void rk_free(rk_set* S) {
	for (size_t i = 0; i < S->n; i++) free(S->c[i].runs);
	free(S->c);
	memset(S, 0, sizeof *S);
}

static int run_push(rk_cluster* c, size_t blk, uint64_t a, uint64_t b) {
	if (c->nruns == c->capruns) {
		size_t nc = c->capruns ? c->capruns * 2 : 8;
		rk_run* nr = realloc(c->runs, nc * sizeof *nr);
		if (!nr) return 0;
		c->runs = nr;
		c->capruns = nc;
	}
	c->runs[c->nruns++] = (rk_run){blk, a, b};
	return 1;
}

static void hex32(const p4_img* I, uint64_t a, uint64_t n, char* out) {
	if (n > 32) n = 32;
	for (uint64_t i = 0; i < n; i++) snprintf(out + 2 * i, 3, "%02x", byte_at(I, a + i));
	out[2 * n] = 0;
}

static int live_block(const p4_img* I, uint64_t a, uint64_t b) {
	return a >= I->base && a < b && b <= I->size;
}

static int zstd_size(const uint8_t* src, size_t n, uint8_t* dst, size_t cap, uint64_t* out) {
	size_t r = ZSTD_compress(dst, cap, src, n, RK_ZSTD_LEVEL);
	if (ZSTD_isError(r)) return DM_EINVAL;
	*out = r;
	return DM_OK;
}

static int cmp_raw_desc(const void* x, const void* y) {
	const rk_cluster *a = x, *b = y;
	if (a->raw != b->raw) return a->raw > b->raw ? -1 : 1;
	return rk_cmp_key(&a->key, &b->key);
}

// one image: its unknown live bytes clustered into S, and the first top_k clusters by raw bytes
// (0 = all) measured as the encoded size of the live-byte stream with their bytes zeroed
static int rank_image(
	const p4_img* I, const dm_alloc_map* M, const lg_map* L, rk_set* S, int top_k, rk_img* info
) {
	memset(info, 0, sizeof *info);
	uint64_t lo = M->heap_base_used, hi = (M->a_max ? M->a_max : lo) + M->trailing_free;
	size_t nb = M->nblocks;
	uint64_t* off = calloc(nb ? nb : 1, sizeof *off);
	if (!off) return DM_ENOMEM;
	uint64_t total = 0;
	int rc = DM_OK;
	for (size_t i = 0; rc == DM_OK && i < nb; i++) {
		uint64_t a = M->blocks[i][0], b = M->blocks[i][1];
		off[i] = total;
		if (!live_block(I, a, b)) continue;
		total += b - a;
		info->live += b - a;
		uint64_t unk = 0, nz = 0;
		for (uint64_t j = a; j < b; j++) {
			if (I->cls[j] != K_NONE) continue;
			unk++;
			nz += byte_at(I, j) != 0;
		}
		if (!unk) continue;
		lg_ev ev;
		int have = lg_find(L, a, &ev);
		rk_key k = {.kind = have ? (int) ev.kind : -1, .usable = usable_class(b - a)};
		shape_of(I, a, b - a, lo, hi, k.shape);
		rk_cluster* c = rk_get(S, &k);
		if (!c) {
			rc = DM_ENOMEM;
			break;
		}
		c->images = 1;
		c->blocks++;
		c->raw += unk;
		c->nonzero += nz;
		if (have) {
			c->requested += ev.requested;
			c->in_request += ev.epoch & 1;
		}
		c->zend_like += zend_like(I, a, b - a);
		info->unknown += unk;
		info->unknown_nz += nz;
		for (uint64_t j = a; rc == DM_OK && j < b;) {
			if (I->cls[j] != K_NONE) {
				j++;
				continue;
			}
			uint64_t s0 = j;
			while (j < b && I->cls[j] == K_NONE) j++;
			if (!run_push(c, i, s0, j)) rc = DM_ENOMEM;
		}
		if (c->nex < RK_EX && rc == DM_OK) {
			rk_ex* e = &c->ex[c->nex++];
			e->img = NULL;
			e->addr = a;
			e->size = b - a;
			hex32(I, a, b - a, e->hex);
		}
	}
	info->clusters = S->n;
	uint8_t *buf = malloc(total ? total : 1), *tmp = malloc(total ? total : 1);
	size_t cap = ZSTD_compressBound(total);
	uint8_t* dst = malloc(cap);
	if (rc == DM_OK && (!buf || !tmp || !dst)) rc = DM_ENOMEM;
	for (size_t i = 0; rc == DM_OK && i < nb; i++) {
		uint64_t a = M->blocks[i][0], b = M->blocks[i][1];
		if (!live_block(I, a, b)) continue;
		for (uint64_t j = a; j < b; j++) buf[off[i] + (j - a)] = byte_at(I, j);
	}
	uint64_t e0 = 0;
	if (rc == DM_OK) rc = zstd_size(buf, total, dst, cap, &e0);
	info->e0 = e0;
	if (rc == DM_OK) qsort(S->c, S->n, sizeof *S->c, cmp_raw_desc);
	size_t lim = top_k > 0 && (size_t) top_k < S->n ? (size_t) top_k : S->n;
	for (size_t q = 0; rc == DM_OK && q < lim; q++) {
		rk_cluster* c = &S->c[q];
		memcpy(tmp, buf, total);
		for (size_t r = 0; r < c->nruns; r++) {
			const rk_run* u = &c->runs[r];
			memset(tmp + off[u->blk] + (u->a - M->blocks[u->blk][0]), 0, u->b - u->a);
		}
		uint64_t ec = 0;
		rc = zstd_size(tmp, total, dst, cap, &ec);
		if (rc != DM_OK) break;
		c->measured = 1;
		c->e0 = e0;
		c->retained = (int64_t) e0 - (int64_t) ec;
		info->measured++;
	}
	free(off);
	free(buf);
	free(tmp);
	free(dst);
	return rc;
}

// adds one image's clusters to G; examples keep the first images they come from
static int rk_merge(rk_set* G, const rk_set* img, const char* name) {
	for (size_t i = 0; i < img->n; i++) {
		const rk_cluster* s = &img->c[i];
		rk_cluster* g = rk_get(G, &s->key);
		if (!g) return DM_ENOMEM;
		g->images += s->images;
		g->blocks += s->blocks;
		g->raw += s->raw;
		g->nonzero += s->nonzero;
		g->requested += s->requested;
		g->in_request += s->in_request;
		g->zend_like += s->zend_like;
		if (s->measured) {
			g->measured++;
			g->e0 += s->e0;
			g->retained += s->retained;
		}
		for (size_t k = 0; k < s->nex && g->nex < RK_EX; k++) {
			g->ex[g->nex] = s->ex[k];
			g->ex[g->nex].img = name;
			g->nex++;
		}
	}
	return DM_OK;
}

// the image's label as its last two path components, for the reports
static void label_of(const char* p, char* out, size_t n) {
	const char *f = strrchr(p, '/'), *s = p;
	if (f && f > p) {
		const char* r = f - 1;
		while (r > p && *r != '/') r--;
		s = *r == '/' ? r + 1 : p;
	}
	snprintf(out, n, "%s", s);
}

static cJSON* cluster_json(const rk_cluster* c) {
	cJSON *o = cJSON_CreateObject(), *ex = cJSON_CreateArray();
	cJSON_AddNumberToObject(o, "kind", c->key.kind);
	cJSON_AddNumberToObject(o, "usable_class", (double) c->key.usable);
	cJSON_AddStringToObject(o, "shape", c->key.shape);
	cJSON_AddNumberToObject(o, "images", (double) c->images);
	cJSON_AddNumberToObject(o, "blocks", (double) c->blocks);
	cJSON_AddNumberToObject(o, "raw_bytes", (double) c->raw);
	cJSON_AddNumberToObject(o, "nonzero_bytes", (double) c->nonzero);
	cJSON_AddNumberToObject(o, "requested_bytes", (double) c->requested);
	cJSON_AddNumberToObject(o, "in_request_blocks", (double) c->in_request);
	cJSON_AddNumberToObject(o, "zend_header_like_blocks", (double) c->zend_like);
	cJSON_AddNumberToObject(o, "measured_images", (double) c->measured);
	cJSON_AddNumberToObject(o, "retained_encoded_bytes", (double) c->retained);
	cJSON_AddNumberToObject(o, "encoded_bytes_measured", (double) c->e0);
	if (c->e0)
		cJSON_AddNumberToObject(o, "share", (double) c->retained / (double) c->e0);
	else
		cJSON_AddNullToObject(o, "share");
	for (size_t k = 0; k < c->nex; k++) {
		cJSON* e = cJSON_CreateObject();
		cJSON_AddStringToObject(e, "image", c->ex[k].img ? c->ex[k].img : "");
		cJSON_AddNumberToObject(e, "addr", (double) c->ex[k].addr);
		cJSON_AddNumberToObject(e, "size", (double) c->ex[k].size);
		cJSON_AddStringToObject(e, "first32", c->ex[k].hex);
		cJSON_AddItemToArray(ex, e);
	}
	cJSON_AddItemToObject(o, "examples", ex);
	return o;
}

// the unknown-class ranking over the listed images: one row per image, the clusters by retained
// encoded bytes in JSON, and the first rows as text
static int rank_main(
	int nimg, char** paths, const char* module, const char* out, const char* txt, int top_k
) {
	dm_buf mod = {0};
	dm_error err = {0};
	dm_static* st = NULL;
	if (dm_read_file(module, &mod, 64u << 20, &err) || dm_static_analyze(mod.p, mod.n, &st, &err)) {
		fprintf(stderr, "p4 zendcensus: module %s: %s\n", module, err.msg);
		dm_buf_free(&mod);
		return 1;
	}
	uint64_t base = (uint64_t) dm_init_extent(st) * DM_PAGE;
	rk_set G = {0};
	char** names = calloc(nimg ? (size_t) nimg : 1, sizeof *names);
	size_t nn = 0;
	cJSON *root = cJSON_CreateObject(), *rows = cJSON_CreateArray();
	cJSON_AddStringToObject(root, "regime", RK_REGIME);
	cJSON_AddNumberToObject(root, "top_per_image", top_k);
	int rc = names ? 0 : 1;
	for (int i = 0; rc == 0 && i < nimg; i++) {
		const char* p = paths[i];
		char label[512];
		label_of(p, label, sizeof label);
		cJSON* row = cJSON_CreateObject();
		cJSON_AddStringToObject(row, "image", label);
		dm_mem m;
		if (dm_raw_image_load(p, &m, &err)) {
			fprintf(stderr, "p4 zendcensus: %s\n", err.msg);
			rc = 1;
			break;
		}
		dm_alloc_map M;
		memset(&M, 0, sizeof M);
		int rec = dm_alloc_recognize_snapshot(p, &m, st, &M, &err);
		if (rec || strcmp(M.family, "dlmalloc") != 0) {
			cJSON_AddStringToObject(row, "skipped", "no dlmalloc map");
			cJSON_AddStringToObject(row, "family", M.family);
			cJSON_AddStringToObject(row, "map_mode", M.mode);
			printf("%s: skipped, no dlmalloc map (family %s, mode %s)\n", label, M.family, M.mode);
			cJSON_AddItemToArray(rows, row);
			dm_alloc_map_free(&M);
			dm_mem_free(&m);
			continue;
		}
		char lp[4096];
		size_t n = strlen(p);
		snprintf(lp, sizeof lp, "%.*s.ledger.bin", (int) (n >= 4 ? n - 4 : n), p);
		dm_buf lb = {0};
		uint32_t count = 0;
		int ok = dm_read_file(lp, &lb, 1u << 30, &err) == DM_OK && lb.n >= LG_HDR &&
				 le32_at(lb.p) == LG_MAGIC && le32_at(lb.p + 8) == LG_REC;
		if (ok) {
			count = le32_at(lb.p + 12);
			ok = lb.n >= LG_HDR + (uint64_t) count * LG_REC;
		}
		if (!ok) {
			cJSON_AddStringToObject(row, "skipped", "no valid ledger");
			printf("%s: skipped, no valid ledger\n", label);
			cJSON_AddItemToArray(rows, row);
			dm_buf_free(&lb);
			dm_alloc_map_free(&M);
			dm_mem_free(&m);
			continue;
		}
		lg_map* L = lg_build(lb.p + LG_HDR, count);
		p4_img I = {
			.m = &m, .size = m.size, .base = base < m.size ? base : m.size, .signed_char = 1
		};
		I.cls = calloc(m.size ? m.size : 1, 1);
		I.reg = calloc(m.size ? m.size : 1, 1);
		rk_set S = {0};
		rk_img info;
		if (!L || !I.cls || !I.reg)
			rc = 1;
		else {
			live_classes(&I, &M);
			rc = rank_image(&I, &M, L, &S, top_k, &info);
		}
		if (rc == 0) {
			char* name = strdup(label);
			if (name) names[nn++] = name;
			rc = name ? rk_merge(&G, &S, name) : 1;
		}
		if (rc == 0) {
			cJSON_AddNumberToObject(row, "live_bytes", (double) info.live);
			cJSON_AddNumberToObject(row, "unknown_bytes", (double) info.unknown);
			cJSON_AddNumberToObject(row, "unknown_nonzero_bytes", (double) info.unknown_nz);
			cJSON_AddNumberToObject(row, "encoded_live_bytes", (double) info.e0);
			cJSON_AddNumberToObject(row, "clusters", (double) info.clusters);
			cJSON_AddNumberToObject(row, "clusters_measured", (double) info.measured);
			cJSON_AddNumberToObject(row, "ledger_records", (double) count);
			printf(
				"%s: live %llu, unknown %llu (nonzero %llu), encoded live %llu, clusters %zu, "
				"measured %zu\n",
				label, (unsigned long long) info.live, (unsigned long long) info.unknown,
				(unsigned long long) info.unknown_nz, (unsigned long long) info.e0, info.clusters,
				info.measured
			);
		}
		cJSON_AddItemToArray(rows, row);
		rk_free(&S);
		lg_free(L);
		dm_buf_free(&lb);
		free(I.inex);
		free(I.reg);
		free(I.cls);
		dm_alloc_map_free(&M);
		dm_mem_free(&m);
	}
	if (rc == 0) {
		qsort(G.c, G.n, sizeof *G.c, cmp_raw_desc);
		cJSON* cl = cJSON_CreateArray();
		for (size_t i = 0; i < G.n; i++) cJSON_AddItemToArray(cl, cluster_json(&G.c[i]));
		cJSON_AddItemToObject(root, "images", rows);
		cJSON_AddItemToObject(root, "clusters", cl);
		char* txt_json = cJSON_Print(root);
		if (!txt_json || dm_write_file(out, txt_json, strlen(txt_json), &err) != DM_OK) rc = 1;
		free(txt_json);
		if (rc == 0 && txt) {
			FILE* f = fopen(txt, "w");
			if (!f)
				rc = 1;
			else {
				fprintf(f, "%s\n", RK_REGIME);
				fprintf(
					f, "%-4s %5s %6s %-5s %6s %8s %12s %12s %8s %6s  %s\n", "rank", "kind",
					"usable", "shape", "images", "blocks", "raw", "retained", "share", "zend",
					"first example"
				);
				for (size_t i = 0; i < G.n && i < RK_TEXT_ROWS; i++) {
					const rk_cluster* c = &G.c[i];
					double share = c->e0 ? (double) c->retained / (double) c->e0 : 0.0;
					fprintf(
						f, "%-4zu %5d %6llu %-5s %6llu %8llu %12llu %12lld %8.4f %6llu  %s\n",
						i + 1, c->key.kind, (unsigned long long) c->key.usable, c->key.shape,
						(unsigned long long) c->images, (unsigned long long) c->blocks,
						(unsigned long long) c->raw, (long long) c->retained, share,
						(unsigned long long) c->zend_like, c->nex ? c->ex[0].hex : ""
					);
				}
				fclose(f);
			}
		}
		if (rc == 0) printf("unknown rank: %zu clusters over %zu images\n", G.n, nn);
	}
	if (rc) fprintf(stderr, "p4 zendcensus: %s\n", err.msg);
	rk_free(&G);
	for (size_t k = 0; k < nn; k++) free(names[k]);
	free(names);
	cJSON_Delete(root);
	dm_static_free(st);
	dm_buf_free(&mod);
	return rc;
}

// #endregion

int dm_p4_zend_main(int argc, char** argv) {
	const char *module = NULL, *out = NULL, *txt = NULL;
	int signed_char = 1, live = 0, rank = 0, top_k = 0;
	char** dirs = calloc(argc + 1, sizeof *dirs);
	int nd = 0;
	for (int i = 2; dirs && i < argc; i++) {
		if (!strcmp(argv[i], "--module") && i + 1 < argc)
			module = argv[++i];
		else if (!strcmp(argv[i], "--out") && i + 1 < argc)
			out = argv[++i];
		else if (!strcmp(argv[i], "--txt") && i + 1 < argc)
			txt = argv[++i];
		else if (!strcmp(argv[i], "--top-per-image") && i + 1 < argc)
			top_k = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--unsigned"))
			signed_char = 0;
		else if (!strcmp(argv[i], "--live"))
			live = 1;
		else if (!strcmp(argv[i], "--rank-unknown"))
			rank = 1;
		else if (argv[i][0] != '-')
			dirs[nd++] = argv[i];
		else
			nd = -1;
		if (nd < 0) break;
	}
	int ok = argc >= 2 && !strcmp(argv[1], "zendcensus") && dirs && nd > 0 && module && out &&
			 (!rank || txt);
	if (!ok) {
		fprintf(
			stderr, "usage: derived p4 zendcensus <chain-dir>... --module <wasm> --out <json> "
					"[--unsigned] [--live]\n"
					"       derived p4 zendcensus <image.mem>... --rank-unknown --module <wasm> "
					"--out <json> --txt <file> [--top-per-image <k>]\n"
		);
		free(dirs);
		return 1;
	}
	int rc = rank ? rank_main(nd, dirs, module, out, txt, top_k)
				  : census_main(nd, dirs, module, out, signed_char, live);
	free(dirs);
	return rc;
}

// #region exports

uint8_t p4_byte(const p4_img* I, uint64_t off) {
	return byte_at(I, off);
}

uint64_t p4_rd(const p4_img* I, uint64_t off, int n) {
	return rd(I, off, n);
}

int p4_str(const p4_img* I, uint64_t p, uint64_t* len, uint64_t* h, p4_stats* S) {
	return str_at(I, p, len, h, S);
}

int p4_arr_at(const p4_img* I, uint64_t p, p4_arr* a) {
	return arr_check(I, p, a) == A_OK;
}

// #endregion

// live-mode byte class of every byte; *cls is malloc'd and the caller frees it
int dm_p4_live_classes(const dm_mem* m, const dm_static* st, const dm_alloc_map* M, uint8_t** cls) {
	uint64_t base = (uint64_t) dm_init_extent(st) * DM_PAGE;
	p4_img I = {.m = m, .size = m->size, .base = base < m->size ? base : m->size, .signed_char = 1};
	I.cls = calloc(m->size ? m->size : 1, 1);
	I.reg = calloc(m->size ? m->size : 1, 1);
	if (!I.cls || !I.reg) {
		free(I.cls);
		free(I.reg);
		return -1;
	}
	live_classes(&I, M);
	free(I.reg);
	free(I.inex);
	*cls = I.cls;
	return 0;
}
