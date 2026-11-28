#ifndef DM_P4ZEND_H
#define DM_P4ZEND_H

#include "engine.h"

#include <stddef.h>
#include <stdint.h>

// #region layouts

// php 8.5.12 (Zend/zend_types.h, zend_string.h, zend_hash.h, from the stack-rig php8.5-src tree)
// on wasm32 with a 64-bit zend_long: pointers and size_t are 4 bytes, zend_long and zend_ulong 8.
// SIZEOF_SIZE_T is 4, so hash slots and the bucket chain links hold byte offsets (32 * index).

#define P4_REF_REFCOUNT 0      // zend_refcounted_h.refcount
#define P4_REF_TYPE_INFO 4     // zend_refcounted_h.u.type_info

#define P4_STR_H 8             // zend_ulong h
#define P4_STR_LEN 16          // size_t len
#define P4_STR_VAL 20          // offsetof(zend_string, val)

#define P4_ARR_FLAGS 8         // u.flags: flags, _unused, nIteratorsCount, _unused2
#define P4_ARR_MASK 12         // nTableMask
#define P4_ARR_DATA 16         // arData / arPacked / arHash
#define P4_ARR_NUSED 20
#define P4_ARR_NELEM 24
#define P4_ARR_TSIZE 28
#define P4_ARR_IPTR 32
#define P4_ARR_NEXTFREE 40     // zend_long, 8-aligned
#define P4_ARR_SIZE 56         // sizeof(HashTable) with padding

#define P4_ZVAL_SIZE 16        // zend_value (8) + u1 (4) + u2 (4)
#define P4_ZVAL_TYPE 8         // u1 low byte: the active type
#define P4_ZVAL_NEXT 12        // u2.next, the hash chain link of a bucket
#define P4_BKT_H 16            // Bucket.h
#define P4_BKT_KEY 24          // Bucket.key
#define P4_BKT_SIZE 32         // sizeof(Bucket) with padding

#define P4_IS_STRING 6
#define P4_IS_ARRAY 7
#define P4_IS_OBJECT 8
#define P4_IS_REFERENCE 10
#define P4_IS_MAX_TYPE 14      // IS_ALIAS_PTR: the class table stores aliases (zend_API.c ZVAL_ALIAS_PTR)

// zend_class_entry (zend.h), 364 bytes of members; the 8-byte HashTable members pad it to 368
#define CE_TYPE 0              // char: ZEND_INTERNAL_CLASS or ZEND_USER_CLASS
#define CE_NAME 4
#define CE_PARENT 8
#define CE_REFCOUNT 12
#define CE_NDPROP 20           // default_properties_count
#define CE_FTAB 40             // function_table, inline HashTable
#define CE_PROPINFO 96         // properties_info, inline HashTable
#define CE_CONST 152           // constants_table, inline HashTable
#define CE_DEFOBJH 272         // default_object_handlers, a pointer into static data
#define CE_FNINDEX 284         // create_object .. unserialize: wasm table indices, 5 words
#define CE_INFO 352            // union info; user.filename at CE_INFO
#define CE_BYTES 364
#define P4_CLASS_INTERNAL 1    // ZEND_INTERNAL_CLASS (zend_compile.h)
#define P4_CLASS_USER 2        // ZEND_USER_CLASS

// zend_object (zend_types.h): properties_table starts at 32 on wasm32 because zval is 8-aligned
#define OBJ_HANDLE 8
#define OBJ_CE 16
#define OBJ_HANDLERS 20
#define OBJ_PROPS 24
#define OBJ_PROPTAB 32

// zend_op_array and zend_internal_function share a prefix up to prop_info at 48 (zend_compile.h)
#define FN_TYPE 0              // ZEND_USER_FUNCTION or ZEND_INTERNAL_FUNCTION
#define FN_NAME 8
#define FN_SCOPE 12
#define FN_NUMARGS 20
#define FN_LAST 60             // number of opcodes
#define FN_OPCODES 64
#define FN_STATICVARS 72
#define FN_VARS 76
#define FN_FILENAME 100
#define FN_LITERALS 120
#define FN_OP_BYTES 152        // sizeof(zend_op_array)
#define IFN_HANDLER 52         // zif_handler, a wasm table index
#define IFN_MODULE 56
#define IFN_BYTES 88           // sizeof(zend_internal_function)
#define P4_FUNC_INTERNAL 1
#define P4_FUNC_USER 2

// zend_reference (zend_types.h): val is a zval at 8, sources at 24
#define REF_VAL 8
#define REF_SOURCES 24
#define REF_BYTES 28

// zend_vm_stack (zend_execute.h): top, end, prev; the header takes one 16-byte slot
#define VM_TOP 0
#define VM_END 4
#define VM_PREV 8
#define VM_HDR 16
#define VM_PAGE 262144         // ZEND_VM_STACK_PAGE_SIZE: 16384 slots of 16 bytes

// zend_execute_data (zend_compile.h): 48 bytes, three call slots
#define FR_OPLINE 0
#define FR_CALL 4
#define FR_RETVAL 8
#define FR_FUNC 12
#define FR_THIS 16             // zval; type_info at FR_THIS + 8, call_info in its top 16 bits
#define FR_PREV 32
#define FR_SYMTAB 36
#define FR_RTC 40
#define FR_EXTRA 44
#define FR_BYTES 48
#define P4_THIS_OBJECT 0x308   // IS_OBJECT_EX: the low 16 bits of This for a method call

#define P4_GC_TYPE_MASK 0x0000000f
#define P4_GC_FLAGS_MASK 0x000003f0
#define P4_GC_NOT_COLLECTABLE 0x10

#define P4_HASH_PACKED 4
#define P4_HASH_UNINIT 8
#define P4_HT_MIN_MASK 0xfffffffeu // HT_MIN_MASK: packed and uninitialized tables
#define P4_HT_MIN_SIZE 8
#define P4_HT_MAX_SIZE 0x02000000  // HT_MAX_SIZE for SIZEOF_SIZE_T 4

// #endregion

// #region image types (p4zend.c fills them; p4fields.c reads them)

// byte classes, one per byte of an image
enum {
	K_NONE,
	K_STATIC,
	K_STR_HEAD,
	K_STR_PAYLOAD,
	K_ARR_HEAD,
	K_BUCKETS,
	K_ZVALS,
	K_HASH,
	K_OPS,
	K_CLASS,
	K_FUNC,
	K_OBJECT,
	K_REF,
	K_VMSTACK,
	K_FRAME,
	K_TEXT, // heuristic: a chunk that is at least 95% text; not a typed class
	K_COUNT
};

#define SAMP_CAP 4
#define OPSAMP_CAP 4

// live mode: where the allocator's walk puts a byte
enum { G_STATIC, G_NOHEAP, G_LIVE, G_FREE, G_META, G_TAIL, G_COUNT };

// why arr_check rejected a header, in the order the checks run
enum {
	A_OK, A_SIZE, A_REFCOUNT, A_GCTYPE, A_FLAGS, A_TSIZE, A_COUNTS, A_UNINIT, A_DATA, A_LAYOUT,
	A_ZVAL, A_KEY, A_NELEM, A_COUNT
};

// the recognizers counted in live mode; the controls cover the first six
enum { R_CLASS, R_FUNC, R_OBJECT, R_REF, R_PAGE, R_FRAME, R_ZVAL, R_TEXT, R_COUNT };

typedef struct {
	uint64_t strings, strings_hashed, hash_match_signed, hash_match_unsigned, hash_discriminating;
	uint64_t mixed, packed, uninit;
	uint64_t slots, slots_match, next_links, next_match, mixed_exact;
	uint64_t near_arr, near_str; // unclaimed headers with the right shape that failed validation
	uint64_t op_runs, op_bytes, ctrl_runs, ctrl_bytes; // live mode: zend_op runs and their control
	uint64_t rec[R_COUNT], ctrl[R_COUNT]; // live mode: hits, and hits 2 bytes off the grid
	// live mode: the same counts by region
	uint64_t fail_arr[G_COUNT][A_COUNT], fail_str[G_COUNT], valid_arr[G_COUNT], inexact[G_COUNT];
} p4_stats;

// dlmalloc's malloc_state at the manifest's mstate; offsets as the ledger85 builds lay it out
#define MS_TOPSIZE 12
#define MS_FOOTPRINT 432
#define MS_MAX_FOOTPRINT 436
#define MS_SEG 448           // msegment: base, then size
#define MS_BYTES 472         // sizeof(malloc_state)

typedef struct {
	int present;
	uint64_t addr, topsize, footprint, max_footprint, seg_base, seg_size;
} p4_mstate;

// a sampled op run: its address and record count
typedef struct {
	uint64_t at, n;
} p4_opsamp;

// a mixed table whose hash index differs from its rebuild (live mode keeps the first INEX_CAP)
typedef struct {
	uint64_t addr, data, n, used, bad_slots, bad_links;
	int g;
} p4_inex;

typedef struct {
	const dm_mem *m;
	uint64_t size, base;
	uint8_t *cls;
	uint8_t *reg; // live mode: a region per byte; NULL in the structural mode
	int signed_char;
	p4_stats st;
	p4_inex *inex;
	size_t ninex;
	// live mode: the first headers in live payloads that failed each check
	uint64_t samp[A_COUNT][SAMP_CAP], samp_bad[A_COUNT][SAMP_CAP];
	uint8_t nsamp[A_COUNT];
	p4_opsamp opsamp[OPSAMP_CAP]; // live mode: every OPSAMP_EVERY-th op run, for hand checks
	int nopsamp;
} p4_img;

typedef struct {
	int kind;      // 0 uninitialized, 1 packed, 2 mixed
	uint64_t data; // arData or arPacked
	uint64_t n;    // nTableSize
	uint64_t hdr;  // the HashTable header's address
	uint64_t bad;  // the bucket that failed A_ZVAL or A_KEY
} p4_arr;

// #endregion

// #region image access (p4zend.c; p4fields.c uses these)

uint8_t p4_byte(const p4_img *I, uint64_t off);
uint64_t p4_rd(const p4_img *I, uint64_t off, int n);
// a validated zend_string at p; h is 0 when the string holds no hash
int p4_str(const p4_img *I, uint64_t p, uint64_t *len, uint64_t *h, p4_stats *S);
// a validated HashTable header at p; the caller checks the data range
int p4_arr_at(const p4_img *I, uint64_t p, p4_arr *a);

// #endregion

// php's zend_inline_hash_func (DJBX33A, high bit set). signed_char selects the signedness of the
// bytes added to the hash; the wasm build decides which one applies (see the census hash_mode).
uint64_t dm_p4_str_hash(const uint8_t *s, size_t n, int signed_char);

// derived p4 zendcensus <chain-dir>... --module <wasm> --out <json>
int dm_p4_zend_main(int argc, char **argv);

// live-mode byte class of every byte; *cls is malloc'd and the caller frees it
int dm_p4_live_classes(const dm_mem *m, const dm_static *st, const dm_alloc_map *M, uint8_t **cls);

// derived p4 fields <chain-dir>... --module <wasm> --out <json>
int dm_p4_fields_main(int argc, char **argv);

#endif
