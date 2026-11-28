#ifndef DM_INSTR_H
#define DM_INSTR_H

#include "engine.h"

// #region counter memory layout

#define DM_INSTR_READS 0u                   // u64 per 4 KiB page of memory 0, 2^20 entries
#define DM_INSTR_WRITES (8u << 20)          // same layout for writes
#define DM_INSTR_HDR (16u << 20)            // u64[8]: [0] sites, [1] sites past the cap, rest 0
#define DM_INSTR_SITES (DM_INSTR_HDR + 64u) // u64 per instrumented site, in code order
#define DM_INSTR_SITE_CAP (1u << 20)        // sites past this share the counter at index SITE_CAP

// trace ring after the site counters, at a fixed offset the rewritten code can name up front: u64
// ticks (loads and stores on memory 0), u64 samples written, then a u32 per sample (bit 31 = write)
#define DM_INSTR_RING ((DM_INSTR_SITES + 8u * (DM_INSTR_SITE_CAP + 1u) + 63u) & ~63u)
#define DM_INSTR_TICK DM_INSTR_RING
#define DM_INSTR_HEAD (DM_INSTR_RING + 8u)
#define DM_INSTR_TRACE (DM_INSTR_RING + 64u)
#define DM_INSTR_TRACE_CAP (1u << 20)
#define DM_INSTR_SAMPLE_EVERY 64u // a power of two; the sampled accesses are the multiples of it
#define DM_INSTR_BYTES (DM_INSTR_TRACE + 4u * DM_INSTR_TRACE_CAP)
#define DM_INSTR_PAGES ((DM_INSTR_BYTES + 65535u) / 65536u)

// working-set regions, present only in a module rewritten with opts.ws, after DM_INSTR_BYTES
// so a dump of the default layout still parses; the header word at DM_INSTR_WS_FLAG is 1 then
#define DM_INSTR_WS_FLAG (DM_INSTR_HDR + 16u)
#define DM_WS_PAGEBITS DM_INSTR_BYTES                  // 1 bit per 4 KiB page, set on access
#define DM_WS_LINEBITS (DM_WS_PAGEBITS + (128u << 10)) // 1 bit per 64 B line, 8 MiB
#define DM_WS_PAGETICK (DM_WS_LINEBITS + (8u << 20))   // u64 tick of the last access per page
#define DM_WS_BLOCKTICK (DM_WS_PAGETICK + (8u << 20))  // same per 64 KiB block
#define DM_WS_HIST (DM_WS_BLOCKTICK + (512u << 10))
// four histograms of DM_WS_BUCKETS {count, sum} u64 pairs: page reuse, page first access, block
// reuse, block first access; bucket k holds values in [2^k, 2^(k+1)), the sum is of the values
#define DM_WS_BUCKETS 64u
#define DM_WS_HIST_SIZE (DM_WS_BUCKETS * 16u)
#define DM_WS_HIST_PAGE DM_WS_HIST // reuse; first access at + HIST_SIZE
#define DM_WS_HIST_BLOCK (DM_WS_HIST + 2u * DM_WS_HIST_SIZE)
// u64 tick of the working-set regions: one per load or store on memory 0 and one per bulk range; it
// is separate from DM_INSTR_TICK so the default regions read the same with the option on
#define DM_WS_TICK (DM_WS_HIST + 4u * DM_WS_HIST_SIZE)
#define DM_WS_BYTES (DM_WS_TICK + 64u)
#define DM_WS_PAGES ((DM_WS_BYTES + 65535u) / 65536u)

// #endregion

// #region rewriter

enum
{
	DM_SITE_LOAD,
	DM_SITE_STORE,
	DM_SITE_FILL,
	DM_SITE_COPY,
	DM_SITE_INIT
};

typedef struct dm_instr_site {
	uint32_t func; // function index (imports included) holding the instruction
	uint32_t off;  // byte offset of the instruction in the input module
	uint8_t kind;  // DM_SITE_*
	uint8_t bytes; // access width for loads and stores (1..16), 0 for bulk ops
} dm_instr_site;

typedef struct dm_instr_info {
	uint32_t counter_mem;   // memory index of the added memory
	uint32_t counter_pages; // its size in 64 KiB pages (min = max)
	uint32_t helper_func;   // function index of the appended page-range helper
	uint32_t nsites;        // instrumented sites (loads, stores, bulk ops on memory 0)
	uint32_t loads, stores, bulk;
	uint32_t skipped;     // memory instructions left alone (atomics, lane ops, other memories)
	dm_instr_site* sites; // nsites entries, malloc'd; caller frees with dm_instr_info_free
} dm_instr_info;

typedef struct dm_instr_opts {
	int ws; // add the working-set regions: bitmaps, last-access ticks and reuse-time histograms
} dm_instr_opts;

// appends the rewritten module to out; DM_ENOTSUP for no memory 0, a 64-bit memory 0, a custom
// page size, a non-func composite type or an opcode wasm.c does not know; DM_EINVAL for malformed
// input; DM_ELIMIT for counts past the limits
int dm_wasm_instrument_access(
	const uint8_t* in, size_t n, dm_buf* out, dm_instr_info* info, dm_error* err
);
// the same with options; a NULL or zero opts gives byte-identical output to the call above
int dm_wasm_instrument_access_opts(
	const uint8_t* in, size_t n, dm_buf* out, dm_instr_info* info, const dm_instr_opts* opts,
	dm_error* err
);
void dm_instr_info_free(dm_instr_info* info);

// #endregion

// #region instruction reader (wasm.c)

// byte length of the one instruction at p (opcode plus immediates) and its opcode key:
// (prefix << 16) | sub-op for the 0xFB..0xFE prefixes, the opcode byte otherwise
#define DM_OPKEY(prefix, sub) (((uint32_t) (prefix) << 16) | (uint32_t) (sub))

// DM_EINVAL for a malformed or truncated instruction, DM_ENOTSUP for an unknown opcode
int dm_wasm_instr_len(const uint8_t* p, size_t n, size_t* len, uint32_t* key);

// #endregion

#endif
