#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "engine.h"
#include "instr.h"
#include "zstd.h"

// not in engine.h yet; defined in minhash.c (see results NEEDS_DECISION)
void dm_minhash_sketch(const uint64_t* hs, size_t n, uint32_t out[64]);

// #region internals

#define NSLOT 1536
#define NPERM 64
#define FNV_OFF 0xcbf29ce484222325ULL
#define FNV_PRIME 0x100000001b3ULL

enum dm_feat
{
	F_SIMD = 1u << 0,
	F_THREADS = 1u << 1,
	F_BULK = 1u << 2,
	F_MV = 1u << 3,
	F_TAIL = 1u << 4,
	F_GC = 1u << 5,
	F_EXC = 1u << 6,
	F_MEM64 = 1u << 7,
	F_MULTIMEM = 1u << 8,
	F_REF = 1u << 9,
};

enum dm_mark
{
	MK_EMS_IMP = 1u << 0,
	MK_EMS_EXP = 1u << 1,
	MK_CTORS = 1u << 2,
	MK_WBG = 1u << 3,
	MK_GO_MOD = 1u << 4,
	MK_GO_NAME = 1u << 5,
	MK_TINYGO = 1u << 6,
	MK_ABORT4 = 1u << 7,
	MK_LIB_AS = 1u << 8,
	MK_RUST_ALLOC = 1u << 9,
	MK_RUST_NAME = 1u << 10,
	MK_DOTNET = 1u << 11,
	MK_KOTLIN = 1u << 12,
	MK_WASI = 1u << 13,
	MK_DLM = 1u << 14,
	MK_EMM = 1u << 15,
	MK_MIM = 1u << 16,
	MK_WEE = 1u << 17,
};

typedef struct rd {
	const uint8_t *base, *p, *end;
} rd;

struct wtype {
	uint8_t gc;
	uint8_t abort4;
	uint32_t nparams, nresults;
};

struct wmod {
	char* name;
	uint32_t len;
	uint64_t n;
};

struct wmem {
	uint64_t min, max;
	uint8_t has_max, shared, is64;
};

struct wtable {
	uint64_t min, max;
	uint8_t has_max, reftype;
};

struct wglobal {
	uint8_t mut, const_ok;
	uint64_t val;
	uint8_t i32;
};

struct wcustom {
	char* name;
	uint64_t bytes;
};

struct dm_static {
	uint8_t
		lenient; // dm_wasm_instr_len: no module context, so index immediates are not range checked
	int parse_ok;
	char parse_error[256];
	uint64_t size;
	uint32_t version;
	uint8_t sec_present[14];
	uint64_t sec_bytes[14];

	struct wcustom* customs;
	uint32_t n_customs, cap_customs;

	char prod_full[3][128];
	const char* prod_hit[3];
	const char* toolchain;
	const char* alloc_hint;

	struct wtype* types;
	uint32_t n_types, cap_types;

	uint32_t n_imports, n_imports_nonwasi;
	struct wmod* mods;
	uint32_t n_mods, cap_mods;

	uint32_t* func_type;
	uint32_t n_funcs, cap_funcs, n_func_imports, n_defined;

	struct wmem* mems;
	uint32_t n_mems, cap_mems;
	struct wtable* tables;
	uint32_t n_tables, cap_tables;
	struct wglobal* globals;
	uint32_t n_globals, cap_globals, n_global_imports;

	uint32_t n_tags, n_elems, n_exports;
	int exp_start, exp_init, exp_mem, exp_entry;
	uint32_t nullary_exports;
	int has_datacount;
	uint32_t datacount;

	uint32_t n_data;
	dm_seg* segs;
	uint64_t data_bytes, data_placed, data_unplaced, zero_runs;
	uint32_t data_active, data_passive;

	uint32_t n_bodies, n_incomplete;
	uint64_t code_bytes;
	uint64_t *raw_h, *shape_h;
	uint32_t raw_distinct, shape_distinct;
	uint64_t opcount[NSLOT];
	uint64_t ins;

	uint32_t feat, marks;
	struct {
		int measured;
		uint64_t pages, zero_pages, data_pages, unique_pages;
		double entropy;
		int64_t zstd;
	} img;

	uint32_t minhash[NPERM];
	double ms;
};

// #endregion

// #region bounded reads

static int rd_u8(rd* r, uint8_t* v) {
	if (r->p >= r->end) return DM_EINVAL;
	*v = *r->p++;
	return 0;
}

// unsigned LEB128, at most ceil(bits / 7) bytes, unused bits of the last byte must be zero
static int leb_u(rd* r, unsigned bits, uint64_t* out) {
	unsigned maxb = (bits + 6) / 7, shift = 0;
	uint64_t v = 0;
	for (unsigned i = 0;; i++) {
		if (r->p >= r->end || i >= maxb) return DM_EINVAL;
		uint8_t b = *r->p++;
		if (i == maxb - 1) {
			unsigned k = bits - 7 * i;
			if ((b & 0x80) || (k < 7 && (b >> k) != 0)) return DM_EINVAL;
		}
		v |= (uint64_t) (b & 0x7f) << shift;
		shift += 7;
		if (!(b & 0x80)) break;
	}
	*out = v;
	return 0;
}

// signed LEB128; the bits above the value in the last byte must repeat its sign bit
static int leb_s(rd* r, unsigned bits, int64_t* out) {
	unsigned maxb = (bits + 6) / 7, shift = 0;
	uint64_t v = 0;
	uint8_t b = 0;
	for (unsigned i = 0;; i++) {
		if (r->p >= r->end || i >= maxb) return DM_EINVAL;
		b = *r->p++;
		if (i == maxb - 1) {
			unsigned k = bits - 7 * i;
			unsigned hi = b >> (k - 1);
			unsigned all = 0x7f >> (k - 1);
			if ((b & 0x80) || hi != ((b >> (k - 1)) & 1 ? all : 0)) return DM_EINVAL;
		}
		v |= (uint64_t) (b & 0x7f) << shift;
		shift += 7;
		if (!(b & 0x80)) break;
	}
	if (shift < 64 && (b & 0x40)) v |= ~0ULL << shift;
	*out = (int64_t) v;
	return 0;
}

static int rd_u32(rd* r, uint32_t* v) {
	uint64_t x;
	if (leb_u(r, 32, &x)) return DM_EINVAL;
	*v = (uint32_t) x;
	return 0;
}

// a vector count; every element takes at least `each` bytes, so the count cannot exceed what is
// left
static int rd_count(rd* r, uint32_t* n, size_t each) {
	if (rd_u32(r, n)) return DM_EINVAL;
	if ((uint64_t) *n * each > (uint64_t) (r->end - r->p)) return DM_EINVAL;
	return 0;
}

static int rd_name(rd* r, const uint8_t** p, uint32_t* n) {
	if (rd_u32(r, n) || *n > (uint64_t) (r->end - r->p)) return DM_EINVAL;
	*p = r->p;
	r->p += *n;
	return 0;
}

// records the first parse failure; later failures keep the first message
static int fail(dm_static* s, const char* m) {
	if (!s->parse_error[0]) snprintf(s->parse_error, sizeof s->parse_error, "%s", m);
	return DM_EINVAL;
}

static int grow_arr(void** p, uint32_t* cap, uint32_t need, size_t esz) {
	if (need <= *cap) return 0;
	uint32_t nc = *cap ? *cap : 8;
	while (nc < need) {
		if (nc > 0x7fffffffu) return DM_ELIMIT;
		nc *= 2;
	}
	void* q = realloc(*p, (size_t) nc * esz);
	if (!q) return DM_ENOMEM;
	*p = q;
	*cap = nc;
	return 0;
}

// #endregion

// #region hashing and names

static uint64_t mix64(uint64_t z) {
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
	return z ^ (z >> 31);
}

static uint64_t fnv_bytes(uint64_t h, const uint8_t* p, size_t n) {
	for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * FNV_PRIME;
	return h;
}

static uint64_t fold(uint64_t h, uint64_t v) {
	return (h ^ v) * FNV_PRIME;
}

static int has_sub(const uint8_t* h, size_t hn, const char* nd) {
	size_t nn = strlen(nd);
	if (hn < nn) return 0;
	for (size_t i = 0; i + nn <= hn; i++)
		if (h[i] == (uint8_t) nd[0] && !memcmp(h + i, nd, nn)) return 1;
	return 0;
}

static int eq(const uint8_t* h, size_t hn, const char* s) {
	size_t n = strlen(s);
	return hn == n && !memcmp(h, s, n);
}

static int add_mod(dm_static* s, const uint8_t* p, uint32_t n) {
	for (uint32_t i = 0; i < s->n_mods; i++)
		if (s->mods[i].len == n && !memcmp(s->mods[i].name, p, n)) {
			s->mods[i].n++;
			return 0;
		}
	if (grow_arr((void**) &s->mods, &s->cap_mods, s->n_mods + 1, sizeof *s->mods)) return DM_ENOMEM;
	char* c = malloc((size_t) n + 1);
	if (!c) return DM_ENOMEM;
	memcpy(c, p, n);
	c[n] = 0;
	s->mods[s->n_mods++] = (struct wmod){c, n, 1};
	return 0;
}

static void mark_alloc(dm_static* s, const uint8_t* p, size_t n) {
	if (has_sub(p, n, "dlmalloc")) s->marks |= MK_DLM;
	if (has_sub(p, n, "emmalloc")) s->marks |= MK_EMM;
	if (has_sub(p, n, "mi_malloc") || has_sub(p, n, "mimalloc")) s->marks |= MK_MIM;
	if (has_sub(p, n, "wee_alloc")) s->marks |= MK_WEE;
}

static void mark_import(
	dm_static* s, const uint8_t* m, size_t ml, const uint8_t* nm, size_t nl, int abort4
) {
	if (has_sub(nm, nl, "emscripten_")) s->marks |= MK_EMS_IMP;
	if (has_sub(nm, nl, "__wbindgen_") || eq(m, ml, "wbg")) s->marks |= MK_WBG;
	if (eq(m, ml, "go") || eq(m, ml, "gojs")) s->marks |= MK_GO_MOD;
	if (eq(m, ml, "dotnet") || has_sub(nm, nl, "mono_")) s->marks |= MK_DOTNET;
	if (eq(m, ml, "kotlin")) s->marks |= MK_KOTLIN;
	if (has_sub(nm, nl, "__wasi_")) s->marks |= MK_WASI;
	if (has_sub(nm, nl, "__rust_alloc")) s->marks |= MK_RUST_ALLOC;
	if (abort4) s->marks |= MK_ABORT4;
	mark_alloc(s, nm, nl);
}

static void mark_export(dm_static* s, const uint8_t* nm, size_t nl) {
	if (has_sub(nm, nl, "_emscripten_") || has_sub(nm, nl, "stackSave")) s->marks |= MK_EMS_EXP;
	if (has_sub(nm, nl, "__wasm_call_ctors")) s->marks |= MK_CTORS;
	if (has_sub(nm, nl, "__wbindgen_")) s->marks |= MK_WBG;
	if (has_sub(nm, nl, "__wasi_")) s->marks |= MK_WASI;
	if (has_sub(nm, nl, "__rust_alloc")) s->marks |= MK_RUST_ALLOC;
	if (has_sub(nm, nl, "mono_")) s->marks |= MK_DOTNET;
	mark_alloc(s, nm, nl);
}

// the name section is scanned as bytes; a name hit is evidence, not a parse
static void mark_names(dm_static* s, const uint8_t* p, size_t n) {
	if (has_sub(p, n, "core::") || has_sub(p, n, "alloc::")) s->marks |= MK_RUST_NAME;
	if (has_sub(p, n, "~lib/")) s->marks |= MK_LIB_AS;
	if (has_sub(p, n, "runtime.")) s->marks |= MK_GO_NAME;
	if (has_sub(p, n, "tinygo")) s->marks |= MK_TINYGO;
	mark_alloc(s, p, n);
}

// #endregion

// #region instruction tables

static const char* const op1_names[256] = {
	[0x00] = "unreachable",
	[0x01] = "nop",
	[0x02] = "block",
	[0x03] = "loop",
	[0x04] = "if",
	[0x05] = "else",
	[0x06] = "try",
	[0x07] = "catch",
	[0x08] = "throw",
	[0x09] = "rethrow",
	[0x0a] = "throw_ref",
	[0x0b] = "end",
	[0x0c] = "br",
	[0x0d] = "br_if",
	[0x0e] = "br_table",
	[0x0f] = "return",
	[0x10] = "call",
	[0x11] = "call_indirect",
	[0x12] = "return_call",
	[0x13] = "return_call_indirect",
	[0x14] = "call_ref",
	[0x15] = "return_call_ref",
	[0x18] = "delegate",
	[0x19] = "catch_all",
	[0x1a] = "drop",
	[0x1b] = "select",
	[0x1c] = "select",
	[0x1f] = "try_table",
	[0x20] = "local.get",
	[0x21] = "local.set",
	[0x22] = "local.tee",
	[0x23] = "global.get",
	[0x24] = "global.set",
	[0x25] = "table.get",
	[0x26] = "table.set",
	[0x28] = "i32.load",
	[0x29] = "i64.load",
	[0x2a] = "f32.load",
	[0x2b] = "f64.load",
	[0x2c] = "i32.load8_s",
	[0x2d] = "i32.load8_u",
	[0x2e] = "i32.load16_s",
	[0x2f] = "i32.load16_u",
	[0x30] = "i64.load8_s",
	[0x31] = "i64.load8_u",
	[0x32] = "i64.load16_s",
	[0x33] = "i64.load16_u",
	[0x34] = "i64.load32_s",
	[0x35] = "i64.load32_u",
	[0x36] = "i32.store",
	[0x37] = "i64.store",
	[0x38] = "f32.store",
	[0x39] = "f64.store",
	[0x3a] = "i32.store8",
	[0x3b] = "i32.store16",
	[0x3c] = "i64.store8",
	[0x3d] = "i64.store16",
	[0x3e] = "i64.store32",
	[0x3f] = "memory.size",
	[0x40] = "memory.grow",
	[0x41] = "i32.const",
	[0x42] = "i64.const",
	[0x43] = "f32.const",
	[0x44] = "f64.const",
	[0x45] = "i32.eqz",
	[0x46] = "i32.eq",
	[0x47] = "i32.ne",
	[0x48] = "i32.lt_s",
	[0x49] = "i32.lt_u",
	[0x4a] = "i32.gt_s",
	[0x4b] = "i32.gt_u",
	[0x4c] = "i32.le_s",
	[0x4d] = "i32.le_u",
	[0x4e] = "i32.ge_s",
	[0x4f] = "i32.ge_u",
	[0x50] = "i64.eqz",
	[0x51] = "i64.eq",
	[0x52] = "i64.ne",
	[0x53] = "i64.lt_s",
	[0x54] = "i64.lt_u",
	[0x55] = "i64.gt_s",
	[0x56] = "i64.gt_u",
	[0x57] = "i64.le_s",
	[0x58] = "i64.le_u",
	[0x59] = "i64.ge_s",
	[0x5a] = "i64.ge_u",
	[0x5b] = "f32.eq",
	[0x5c] = "f32.ne",
	[0x5d] = "f32.lt",
	[0x5e] = "f32.gt",
	[0x5f] = "f32.le",
	[0x60] = "f32.ge",
	[0x61] = "f64.eq",
	[0x62] = "f64.ne",
	[0x63] = "f64.lt",
	[0x64] = "f64.gt",
	[0x65] = "f64.le",
	[0x66] = "f64.ge",
	[0x67] = "i32.clz",
	[0x68] = "i32.ctz",
	[0x69] = "i32.popcnt",
	[0x6a] = "i32.add",
	[0x6b] = "i32.sub",
	[0x6c] = "i32.mul",
	[0x6d] = "i32.div_s",
	[0x6e] = "i32.div_u",
	[0x6f] = "i32.rem_s",
	[0x70] = "i32.rem_u",
	[0x71] = "i32.and",
	[0x72] = "i32.or",
	[0x73] = "i32.xor",
	[0x74] = "i32.shl",
	[0x75] = "i32.shr_s",
	[0x76] = "i32.shr_u",
	[0x77] = "i32.rotl",
	[0x78] = "i32.rotr",
	[0x79] = "i64.clz",
	[0x7a] = "i64.ctz",
	[0x7b] = "i64.popcnt",
	[0x7c] = "i64.add",
	[0x7d] = "i64.sub",
	[0x7e] = "i64.mul",
	[0x7f] = "i64.div_s",
	[0x80] = "i64.div_u",
	[0x81] = "i64.rem_s",
	[0x82] = "i64.rem_u",
	[0x83] = "i64.and",
	[0x84] = "i64.or",
	[0x85] = "i64.xor",
	[0x86] = "i64.shl",
	[0x87] = "i64.shr_s",
	[0x88] = "i64.shr_u",
	[0x89] = "i64.rotl",
	[0x8a] = "i64.rotr",
	[0x8b] = "f32.abs",
	[0x8c] = "f32.neg",
	[0x8d] = "f32.ceil",
	[0x8e] = "f32.floor",
	[0x8f] = "f32.trunc",
	[0x90] = "f32.nearest",
	[0x91] = "f32.sqrt",
	[0x92] = "f32.add",
	[0x93] = "f32.sub",
	[0x94] = "f32.mul",
	[0x95] = "f32.div",
	[0x96] = "f32.min",
	[0x97] = "f32.max",
	[0x98] = "f32.copysign",
	[0x99] = "f64.abs",
	[0x9a] = "f64.neg",
	[0x9b] = "f64.ceil",
	[0x9c] = "f64.floor",
	[0x9d] = "f64.trunc",
	[0x9e] = "f64.nearest",
	[0x9f] = "f64.sqrt",
	[0xa0] = "f64.add",
	[0xa1] = "f64.sub",
	[0xa2] = "f64.mul",
	[0xa3] = "f64.div",
	[0xa4] = "f64.min",
	[0xa5] = "f64.max",
	[0xa6] = "f64.copysign",
	[0xa7] = "i32.wrap_i64",
	[0xa8] = "i32.trunc_f32_s",
	[0xa9] = "i32.trunc_f32_u",
	[0xaa] = "i32.trunc_f64_s",
	[0xab] = "i32.trunc_f64_u",
	[0xac] = "i64.extend_i32_s",
	[0xad] = "i64.extend_i32_u",
	[0xae] = "i64.trunc_f32_s",
	[0xaf] = "i64.trunc_f32_u",
	[0xb0] = "i64.trunc_f64_s",
	[0xb1] = "i64.trunc_f64_u",
	[0xb2] = "f32.convert_i32_s",
	[0xb3] = "f32.convert_i32_u",
	[0xb4] = "f32.convert_i64_s",
	[0xb5] = "f32.convert_i64_u",
	[0xb6] = "f32.demote_f64",
	[0xb7] = "f64.convert_i32_s",
	[0xb8] = "f64.convert_i32_u",
	[0xb9] = "f64.convert_i64_s",
	[0xba] = "f64.convert_i64_u",
	[0xbb] = "f64.promote_f32",
	[0xbc] = "i32.reinterpret_f32",
	[0xbd] = "i64.reinterpret_f64",
	[0xbe] = "f32.reinterpret_i32",
	[0xbf] = "f64.reinterpret_i64",
	[0xc0] = "i32.extend8_s",
	[0xc1] = "i32.extend16_s",
	[0xc2] = "i64.extend8_s",
	[0xc3] = "i64.extend16_s",
	[0xc4] = "i64.extend32_s",
	[0xd0] = "ref.null",
	[0xd1] = "ref.is_null",
	[0xd2] = "ref.func",
	[0xd3] = "ref.eq",
	[0xd4] = "ref.as_non_null",
	[0xd5] = "br_on_null",
	[0xd6] = "br_on_non_null",
};

static int op_known(uint32_t key) {
	if (key < 0x100) return op1_names[key] != NULL;
	uint32_t p = key >> 16, sub = key & 0xffff;
	switch (p) {
		case 0xfb: return sub <= 0x1e;
		case 0xfc: return sub <= 0x11;
		case 0xfd: return sub <= 0x113;
		case 0xfe: return sub <= 0x03 || (sub >= 0x10 && sub <= 0x4e);
	}
	return 0;
}

// histogram slot: 0-255 single byte, then 0xfc, 0xfb, 0xfd, 0xfe subops
static uint32_t key_slot(uint32_t key) {
	if (key < 0x100) return key;
	uint32_t sub = key & 0xffff;
	switch (key >> 16) {
		case 0xfc: return 256 + sub;
		case 0xfb: return 512 + sub;
		case 0xfd: return 768 + sub;
	}
	return 1280 + sub;
}

static void slot_name(uint32_t slot, char* buf, size_t n) {
	if (slot < 256)
		snprintf(buf, n, "%s", op1_names[slot]);
	else if (slot < 512)
		snprintf(buf, n, "fc.%02x", slot - 256);
	else if (slot < 768)
		snprintf(buf, n, "fb.%02x", slot - 512);
	else if (slot < 1280)
		snprintf(buf, n, "fd.%02x", slot - 768);
	else
		snprintf(buf, n, "fe.%02x", slot - 1280);
}

static uint32_t op_feature(uint32_t key) {
	if (key < 0x100) {
		switch (key) {
			case 0x06:
			case 0x07:
			case 0x08:
			case 0x09:
			case 0x0a:
			case 0x18:
			case 0x19:
			case 0x1f: return F_EXC;
			case 0x12:
			case 0x13:
			case 0x14:
			case 0x15: return F_TAIL;
			case 0x25:
			case 0x26:
			case 0xd0:
			case 0xd1:
			case 0xd2: return F_REF;
			case 0xd3:
			case 0xd4:
			case 0xd5:
			case 0xd6: return F_GC;
		}
		return 0;
	}
	switch (key >> 16) {
		case 0xfb: return F_GC | F_REF;
		case 0xfc: {
			uint32_t sub = key & 0xffff;
			if (sub >= 8 && sub <= 11) return F_BULK;
			if (sub >= 12) return F_REF;
			return 0;
		}
		case 0xfd: return F_SIMD;
	}
	return F_THREADS;
}

// #endregion

// #region instruction reader

// a value type; sets the feature bits the type implies
static int rd_valtype(rd* r, dm_static* s, uint8_t* t) {
	uint8_t b;
	if (rd_u8(r, &b)) return DM_EINVAL;
	switch (b) {
		case 0x7f:
		case 0x7e:
		case 0x7d:
		case 0x7c: break;
		case 0x7b: s->feat |= F_SIMD; break;
		case 0x74:
		case 0x73:
		case 0x72:
		case 0x71:
		case 0x70:
		case 0x6f:
		case 0x6e:
		case 0x6d:
		case 0x6c:
		case 0x6b:
		case 0x6a:
		case 0x69: s->feat |= F_REF; break;
		case 0x63:
		case 0x64: {
			int64_t ht;
			if (leb_s(r, 33, &ht)) return DM_EINVAL;
			s->feat |= F_REF;
			break;
		}
		default: return DM_EINVAL;
	}
	*t = b;
	return 0;
}

typedef struct sink {
	void* u;
	void (*op)(void* u, uint32_t key);
	void (*imm)(void* u, uint64_t v, int index);
} sink;

static int imm_u32(rd* r, const sink* k, int index) {
	uint64_t v;
	if (leb_u(r, 32, &v)) return DM_EINVAL;
	k->imm(k->u, v, index);
	return 0;
}

static int imm_byte(rd* r, const sink* k, int index) {
	uint8_t b;
	if (rd_u8(r, &b)) return DM_EINVAL;
	k->imm(k->u, b, index);
	return 0;
}

// a heap type or a block type: index for a type, value for an abstract type or an empty block
static int imm_s33(rd* r, dm_static* s, const sink* k, int* index) {
	int64_t v;
	if (leb_s(r, 33, &v)) return DM_EINVAL;
	if (v >= 0) {
		if (!s->lenient && v >= (int64_t) s->n_types) return DM_EINVAL;
		*index = 1;
	}
	else {
		*index = 0;
	}
	k->imm(k->u, (uint64_t) v, *index);
	return 0;
}

static int imm_blocktype(rd* r, dm_static* s, const sink* k) {
	int index;
	int64_t v;
	if (leb_s(r, 33, &v)) return DM_EINVAL;
	if (v >= 0) {
		if (!s->lenient) {
			if (v >= (int64_t) s->n_types) return DM_EINVAL;
			const struct wtype* t = &s->types[v];
			if (t->nparams > 1 || t->nresults > 1) s->feat |= F_MV;
		}
		index = 1;
	}
	else {
		index = 0;
	}
	k->imm(k->u, (uint64_t) v, index);
	return 0;
}

static int imm_memarg(rd* r, dm_static* s, const sink* k) {
	uint64_t align, memidx = 0, off;
	if (leb_u(r, 32, &align)) return DM_EINVAL;
	k->imm(k->u, align, 0);
	if (align & 0x40) {
		if (leb_u(r, 32, &memidx) || (!s->lenient && memidx >= s->n_mems)) return DM_EINVAL;
		k->imm(k->u, memidx, 0);
	}
	int is64 = s->lenient || (memidx < s->n_mems && s->mems[memidx].is64);
	if (leb_u(r, is64 ? 64 : 32, &off)) return DM_EINVAL;
	k->imm(k->u, off, 0);
	return 0;
}

static int imm_fixed(rd* r, const sink* k, int nbytes, int index) {
	for (int i = 0; i < nbytes; i++)
		if (imm_byte(r, k, index)) return DM_EINVAL;
	return 0;
}

// the immediates of one instruction, in encoding order
static int imms(rd* r, dm_static* s, const sink* k, uint32_t key) {
	uint64_t v;
	int index;
	if (key < 0x100) {
		switch (key) {
			case 0x02:
			case 0x03:
			case 0x04:
			case 0x06: return imm_blocktype(r, s, k);
			case 0x07:
			case 0x08: return imm_u32(r, k, 1);
			case 0x09:
			case 0x0c:
			case 0x0d:
			case 0x18:
			case 0xd5:
			case 0xd6: return imm_u32(r, k, 0);
			case 0x0e: {
				uint32_t n;
				if (rd_count(r, &n, 1)) return DM_EINVAL;
				for (uint32_t i = 0; i <= n; i++)
					if (imm_u32(r, k, 0)) return DM_EINVAL;
				return 0;
			}
			case 0x10:
			case 0x12:
			case 0x14:
			case 0x15:
			case 0xd2: return imm_u32(r, k, 1);
			case 0x11:
			case 0x13: return imm_u32(r, k, 1) || imm_u32(r, k, 1) ? DM_EINVAL : 0;
			case 0x1c: {
				uint32_t n;
				uint8_t t;
				if (rd_count(r, &n, 1)) return DM_EINVAL;
				for (uint32_t i = 0; i < n; i++)
					if (rd_valtype(r, s, &t)) return DM_EINVAL;
				return 0;
			}
			case 0x1f: {
				uint32_t n;
				if (imm_blocktype(r, s, k) || rd_count(r, &n, 2)) return DM_EINVAL;
				for (uint32_t i = 0; i < n; i++) {
					uint8_t kind;
					if (rd_u8(r, &kind) || kind > 3) return DM_EINVAL;
					k->imm(k->u, kind, 0);
					if (kind <= 1 && imm_u32(r, k, 1)) return DM_EINVAL;
					if (imm_u32(r, k, 0)) return DM_EINVAL;
				}
				return 0;
			}
			case 0x20:
			case 0x21:
			case 0x22:
			case 0x23:
			case 0x24:
			case 0x25:
			case 0x26: return imm_u32(r, k, 1);
			case 0x3f:
			case 0x40: return imm_u32(r, k, 0);
			case 0x41: {
				int64_t x;
				if (leb_s(r, 32, &x)) return DM_EINVAL;
				k->imm(k->u, (uint64_t) x, 0);
				return 0;
			}
			case 0x42: {
				int64_t x;
				if (leb_s(r, 64, &x)) return DM_EINVAL;
				k->imm(k->u, (uint64_t) x, 0);
				return 0;
			}
			case 0x43:
			case 0x44: {
				int n = key == 0x43 ? 4 : 8;
				v = 0;
				for (int i = 0; i < n; i++) {
					uint8_t b;
					if (rd_u8(r, &b)) return DM_EINVAL;
					v |= (uint64_t) b << (8 * i);
				}
				k->imm(k->u, v, 0);
				return 0;
			}
			case 0xd0: return imm_s33(r, s, k, &index) ? DM_EINVAL : 0;
		}
		if (key >= 0x28 && key <= 0x3e) return imm_memarg(r, s, k);
		return 0;
	}

	uint32_t sub = key & 0xffff;
	switch (key >> 16) {
		case 0xfc:
			switch (sub) {
				case 8: return imm_u32(r, k, 1) || imm_u32(r, k, 0) ? DM_EINVAL : 0;
				case 9: return imm_u32(r, k, 1);
				case 10: return imm_u32(r, k, 0) || imm_u32(r, k, 0) ? DM_EINVAL : 0;
				case 11: return imm_u32(r, k, 0);
				case 12: return imm_u32(r, k, 1) || imm_u32(r, k, 1) ? DM_EINVAL : 0;
				case 13: return imm_u32(r, k, 1);
				case 14: return imm_u32(r, k, 1) || imm_u32(r, k, 1) ? DM_EINVAL : 0;
				case 15:
				case 16:
				case 17: return imm_u32(r, k, 1);
			}
			return 0;
		case 0xfb:
			// gc: type, field and data/elem indices are index immediates; labels and counts are
			// values
			switch (sub) {
				case 0x00:
				case 0x01:
				case 0x06:
				case 0x07:
				case 0x0b:
				case 0x0c:
				case 0x0d:
				case 0x0e:
				case 0x10: return imm_u32(r, k, 1);
				case 0x02:
				case 0x03:
				case 0x04:
				case 0x05: return imm_u32(r, k, 1) || imm_u32(r, k, 0);
				case 0x08: return imm_u32(r, k, 1) || imm_u32(r, k, 0);
				case 0x09:
				case 0x0a:
				case 0x11:
				case 0x12:
				case 0x13: return imm_u32(r, k, 1) || imm_u32(r, k, 1);
				case 0x14:
				case 0x15:
				case 0x16:
				case 0x17: return imm_s33(r, s, k, &index) ? DM_EINVAL : 0;
				case 0x18:
				case 0x19:
					return imm_byte(r, k, 0) || imm_u32(r, k, 0) || imm_s33(r, s, k, &index) ||
						   imm_s33(r, s, k, &index);
			}
			return 0;
		case 0xfd:
			if (sub <= 0x0b) return imm_memarg(r, s, k);
			if (sub == 0x0c || sub == 0x0d) return imm_fixed(r, k, 16, 0);
			if (sub >= 0x15 && sub <= 0x22) return imm_fixed(r, k, 1, 0);
			if (sub >= 0x54 && sub <= 0x5b) return imm_memarg(r, s, k) || imm_fixed(r, k, 1, 0);
			if (sub == 0x5c || sub == 0x5d) return imm_memarg(r, s, k);
			return 0;
		case 0xfe:
			if (sub <= 0x02 || (sub >= 0x10 && sub <= 0x4e)) return imm_memarg(r, s, k);
			if (sub == 0x03) return imm_fixed(r, k, 1, 0);
			return 0;
	}
	return 0;
}

static int read_instr(rd* r, dm_static* s, const sink* k) {
	uint8_t op;
	uint64_t sub = 0;
	uint32_t key;
	if (rd_u8(r, &op)) return DM_EINVAL;
	key = op;
	if (op >= 0xfb && op <= 0xfe) {
		if (leb_u(r, 32, &sub)) return DM_EINVAL;
		if (sub > 0xffff) return 1;
		key = ((uint32_t) op << 16) | (uint32_t) sub;
	}
	if (!op_known(key)) return 1;
	s->feat |= op_feature(key);
	k->op(k->u, key);
	return imms(r, s, k, key) ? DM_EINVAL : 0;
}

static void len_op(void* u, uint32_t key) {
	*(uint32_t*) u = key;
}

static void len_imm(void* u, uint64_t v, int index) {
	(void) u;
	(void) v;
	(void) index;
}

// key is (prefix << 16) | sub-op for 0xFB..0xFE, the opcode byte otherwise; index immediates are
// not range checked because no module context exists here
int dm_wasm_instr_len(const uint8_t* p, size_t n, size_t* len, uint32_t* key) {
	static _Thread_local dm_static ctx = {.lenient = 1};
	uint32_t k = 0;
	sink sk = {&k, len_op, len_imm};
	rd r = {p, p, p + n};
	int rc = read_instr(&r, &ctx, &sk);
	if (rc < 0) return DM_EINVAL;
	if (rc > 0) return DM_ENOTSUP;
	*len = (size_t) (r.p - p);
	*key = k;
	return DM_OK;
}

// #endregion

// #region constant expressions

typedef struct cctx {
	uint32_t key;
	uint64_t v[2];
	int nv;
} cctx;

static void cop_op(void* u, uint32_t key) {
	cctx* c = u;
	c->key = key;
	c->nv = 0;
}

static void cop_imm(void* u, uint64_t v, int index) {
	cctx* c = u;
	(void) index;
	if (c->nv < 2) c->v[c->nv] = v;
	c->nv++;
}

// returns 0 and the value when the expression is constant and evaluable, 1 when it is valid but
// not evaluable here, DM_EINVAL on a malformed or unknown instruction; always consumes the
// expression
static int eval_const(rd* r, dm_static* s, uint64_t* val) {
	uint64_t st[8];
	unsigned sp = 0;
	int ok = 1;
	for (;;) {
		cctx c = {0, {0, 0}, 0};
		sink k = {&c, cop_op, cop_imm};
		int rc = read_instr(r, s, &k);
		if (rc == 1) {
			snprintf(
				s->parse_error, sizeof s->parse_error, "unknown opcode in constant expression"
			);
			return DM_EINVAL;
		}
		if (rc) return rc;
		switch (c.key) {
			case 0x0b:
				if (!ok || sp != 1) return 1;
				*val = st[0];
				return 0;
			case 0x41:
			case 0x42:
				if (sp >= 8 || c.nv < 1) {
					ok = 0;
					break;
				}
				st[sp++] = c.key == 0x41 ? (uint32_t) c.v[0] : c.v[0];
				break;
			case 0x23:
				if (c.nv < 1 || c.v[0] < s->n_global_imports || c.v[0] >= s->n_globals ||
					!s->globals[c.v[0]].const_ok || sp >= 8) {
					ok = 0;
					break;
				}
				st[sp++] = s->globals[c.v[0]].val;
				break;
			case 0x6a:
			case 0x6b:
			case 0x6c:
			case 0x7c:
			case 0x7d:
			case 0x7e: {
				if (sp < 2) {
					ok = 0;
					break;
				}
				uint64_t b = st[--sp], a = st[--sp], x = 0;
				switch (c.key) {
					case 0x6a: x = (uint32_t) (a + b); break;
					case 0x6b: x = (uint32_t) (a - b); break;
					case 0x6c: x = (uint32_t) (a * b); break;
					case 0x7c: x = a + b; break;
					case 0x7d: x = a - b; break;
					default: x = a * b; break;
				}
				st[sp++] = x;
				break;
			}
			default: ok = 0; break;
		}
	}
}

// #endregion

// #region sections

static int rd_limits(
	rd* r, int is_mem, uint64_t* min, uint64_t* max, uint8_t* has_max, uint8_t* shared,
	uint8_t* is64
) {
	uint8_t f;
	if (rd_u8(r, &f)) return DM_EINVAL;
	if (is_mem ? (f & ~7u) : (f & ~5u)) return DM_EINVAL;
	*has_max = f & 1;
	*shared = is_mem ? (f >> 1) & 1 : 0;
	*is64 = (f >> 2) & 1;
	if (*shared && !*has_max) return DM_EINVAL;
	unsigned bits = *is64 ? 64 : 32;
	if (leb_u(r, bits, min)) return DM_EINVAL;
	if (*has_max && leb_u(r, bits, max)) return DM_EINVAL;
	if (!*has_max) *max = 0;
	uint64_t cap = *is64 ? (1ULL << 48) : 65536;
	if (is_mem && (*min > cap || (*has_max && *max > cap))) return DM_EINVAL;
	if (*has_max && *max < *min) return DM_EINVAL;
	return 0;
}

static int push_func(dm_static* s, uint32_t t) {
	if (grow_arr((void**) &s->func_type, &s->cap_funcs, s->n_funcs + 1, sizeof(uint32_t)))
		return DM_ENOMEM;
	s->func_type[s->n_funcs++] = t;
	return 0;
}

static int push_mem(dm_static* s, struct wmem m) {
	if (grow_arr((void**) &s->mems, &s->cap_mems, s->n_mems + 1, sizeof *s->mems)) return DM_ENOMEM;
	s->mems[s->n_mems++] = m;
	return 0;
}

static int push_table(dm_static* s, struct wtable t) {
	if (grow_arr((void**) &s->tables, &s->cap_tables, s->n_tables + 1, sizeof *s->tables))
		return DM_ENOMEM;
	s->tables[s->n_tables++] = t;
	return 0;
}

static int push_global(dm_static* s, struct wglobal g) {
	if (grow_arr((void**) &s->globals, &s->cap_globals, s->n_globals + 1, sizeof *s->globals))
		return DM_ENOMEM;
	s->globals[s->n_globals++] = g;
	return 0;
}

static int push_type(dm_static* s, uint8_t gc, uint8_t ab4, uint32_t np, uint32_t nr) {
	if (grow_arr((void**) &s->types, &s->cap_types, s->n_types + 1, sizeof *s->types))
		return DM_ENOMEM;
	s->types[s->n_types++] = (struct wtype){gc, ab4, np, nr};
	if (nr > 1) s->feat |= F_MV;
	return 0;
}

// one composite type after its optional sub prefix; gc types set the gc feature
static int rd_composite(rd* r, dm_static* s, uint8_t tag) {
	uint8_t comp = tag;
	if (tag == 0x50 || tag == 0x4f) {
		uint32_t ns;
		if (rd_count(r, &ns, 1)) return DM_EINVAL;
		for (uint32_t i = 0; i < ns; i++) {
			uint64_t x;
			if (leb_u(r, 32, &x)) return DM_EINVAL;
		}
		if (rd_u8(r, &comp)) return DM_EINVAL;
	}
	switch (comp) {
		case 0x60: {
			uint32_t np, nr;
			uint8_t t;
			if (rd_count(r, &np, 1)) return DM_EINVAL;
			uint8_t ab4 = np == 4;
			for (uint32_t i = 0; i < np; i++) {
				if (rd_valtype(r, s, &t)) return DM_EINVAL;
				if (t != 0x7f) ab4 = 0;
			}
			if (rd_count(r, &nr, 1)) return DM_EINVAL;
			for (uint32_t i = 0; i < nr; i++)
				if (rd_valtype(r, s, &t)) return DM_EINVAL;
			return push_type(s, 0, ab4, np, nr);
		}
		case 0x5f:
		case 0x5e: {
			uint32_t nf = 1;
			if (comp == 0x5f && rd_count(r, &nf, 2)) return DM_EINVAL;
			for (uint32_t i = 0; i < nf; i++) {
				uint8_t t, mut;
				if (r->p >= r->end) return DM_EINVAL;
				if (*r->p == 0x78 || *r->p == 0x77)
					r->p++;
				else if (rd_valtype(r, s, &t))
					return DM_EINVAL;
				if (rd_u8(r, &mut) || mut > 1) return DM_EINVAL;
			}
			return push_type(s, 1, 0, 0, 0);
		}
	}
	return DM_EINVAL;
}

static int sec_custom_producers(rd* r, dm_static* s) {
	uint32_t nf;
	if (rd_u32(r, &nf)) return 0;
	for (uint32_t i = 0; i < nf; i++) {
		const uint8_t *fp, *vp;
		uint32_t fl, nv, vl;
		if (rd_name(r, &fp, &fl)) return 0;
		int slot = eq(fp, fl, "language")       ? 0
				   : eq(fp, fl, "processed-by") ? 1
				   : eq(fp, fl, "sdk")          ? 2
												: -1;
		if (rd_u32(r, &nv)) return 0;
		for (uint32_t j = 0; j < nv; j++) {
			const uint8_t* ver;
			uint32_t verl;
			if (rd_name(r, &vp, &vl)) return 0;
			if (rd_name(r, &ver, &verl)) return 0;
			if (slot < 0 || s->prod_hit[slot]) continue;
			char low[96];
			size_t n = vl < sizeof low - 1 ? vl : sizeof low - 1;
			for (size_t c = 0; c < n; c++)
				low[c] = (char) (vp[c] >= 'A' && vp[c] <= 'Z' ? vp[c] + 32 : vp[c]);
			low[n] = 0;
			if (j == 0)
				snprintf(
					s->prod_full[slot], sizeof s->prod_full[slot], "%.*s%s%.*s", (int) vl,
					(const char*) vp, verl ? " " : "", (int) verl, (const char*) ver
				);
			const char* hit = NULL;
			if (strstr(low, "emscripten"))
				hit = "emscripten";
			else if (strstr(low, "wasm-bindgen"))
				hit = "wasm-bindgen";
			else if (!strcmp(low, "tinygo"))
				hit = "tinygo";
			else if (!strcmp(low, "go"))
				hit = "go";
			else if (strstr(low, "assemblyscript"))
				hit = "assemblyscript";
			else if (strstr(low, "rust"))
				hit = "rust";
			else if (!strcmp(low, "zig"))
				hit = "zig";
			else if (!strcmp(low, "c#") || !strcmp(low, "dotnet") || strstr(low, ".net"))
				hit = "dotnet";
			else if (!strcmp(low, "kotlin"))
				hit = "kotlin";
			else if (!strcmp(low, "swift"))
				hit = "swift";
			else if (strstr(low, "wasi-sdk") || strstr(low, "clang"))
				hit = "wasi-sdk";
			s->prod_hit[slot] = hit;
		}
	}
	return 0;
}

static int sec_custom(rd* r, dm_static* s) {
	const uint8_t* nm;
	uint32_t nl;
	const uint8_t* start = r->p;
	if (rd_name(r, &nm, &nl)) return DM_EINVAL;
	if (grow_arr((void**) &s->customs, &s->cap_customs, s->n_customs + 1, sizeof *s->customs))
		return DM_ENOMEM;
	char* c = malloc((size_t) nl + 1);
	if (!c) return DM_ENOMEM;
	memcpy(c, nm, nl);
	c[nl] = 0;
	s->customs[s->n_customs].name = c;
	s->customs[s->n_customs].bytes = (uint64_t) (r->end - start);
	s->n_customs++;
	if (eq(nm, nl, "producers")) {
		rd pr = *r;
		sec_custom_producers(&pr, s);
	}
	else if (eq(nm, nl, "name")) {
		mark_names(s, r->p, (size_t) (r->end - r->p));
	}
	return 0;
}

static int sec_type(rd* r, dm_static* s) {
	uint32_t n;
	if (rd_count(r, &n, 1)) return DM_EINVAL;
	for (uint32_t i = 0; i < n; i++) {
		uint8_t tag;
		if (rd_u8(r, &tag)) return DM_EINVAL;
		if (tag == 0x4e) {
			uint32_t g;
			if (rd_count(r, &g, 1)) return DM_EINVAL;
			for (uint32_t j = 0; j < g; j++) {
				uint8_t t2;
				if (rd_u8(r, &t2) || rd_composite(r, s, t2)) return DM_EINVAL;
			}
		}
		else if (rd_composite(r, s, tag)) {
			return DM_EINVAL;
		}
	}
	return 0;
}

static int rd_table_reftype(rd* r, dm_static* s, uint8_t* t);

static int sec_import(rd* r, dm_static* s) {
	uint32_t n;
	if (rd_count(r, &n, 4)) return DM_EINVAL;
	s->n_imports = n;
	for (uint32_t i = 0; i < n; i++) {
		const uint8_t *m, *nm;
		uint32_t ml, nl;
		uint8_t kind;
		if (rd_name(r, &m, &ml) || rd_name(r, &nm, &nl) || rd_u8(r, &kind)) return DM_EINVAL;
		if (add_mod(s, m, ml)) return DM_ENOMEM;
		if (!eq(m, ml, "wasi_snapshot_preview1") && !eq(m, ml, "wasi_unstable"))
			s->n_imports_nonwasi++;
		int abort4 = 0;
		switch (kind) {
			case 0: {
				uint64_t t;
				if (leb_u(r, 32, &t) || t >= s->n_types) return DM_EINVAL;
				abort4 = eq(m, ml, "env") && eq(nm, nl, "abort") && s->types[t].abort4;
				if (push_func(s, (uint32_t) t)) return DM_ENOMEM;
				s->n_func_imports++;
				break;
			}
			case 1: {
				struct wtable tb = {0, 0, 0, 0};
				uint8_t shared, is64;
				if (rd_table_reftype(r, s, &tb.reftype)) return DM_EINVAL;
				if (rd_limits(r, 0, &tb.min, &tb.max, &tb.has_max, &shared, &is64))
					return DM_EINVAL;
				if (push_table(s, tb)) return DM_ENOMEM;
				break;
			}
			case 2: {
				struct wmem mm = {0, 0, 0, 0, 0};
				if (rd_limits(r, 1, &mm.min, &mm.max, &mm.has_max, &mm.shared, &mm.is64))
					return DM_EINVAL;
				if (push_mem(s, mm)) return DM_ENOMEM;
				break;
			}
			case 3: {
				uint8_t t, mut;
				if (rd_valtype(r, s, &t) || rd_u8(r, &mut) || mut > 1) return DM_EINVAL;
				if (push_global(s, (struct wglobal){mut, 0, 0, 0})) return DM_ENOMEM;
				s->n_global_imports++;
				break;
			}
			case 4: {
				uint8_t attr;
				uint64_t t;
				if (rd_u8(r, &attr) || attr != 0 || leb_u(r, 32, &t) || t >= s->n_types)
					return DM_EINVAL;
				s->n_tags++;
				s->feat |= F_EXC;
				break;
			}
			default: return DM_EINVAL;
		}
		mark_import(s, m, ml, nm, nl, abort4);
	}
	return 0;
}

static int sec_function(rd* r, dm_static* s) {
	uint32_t n;
	if (rd_count(r, &n, 1)) return DM_EINVAL;
	for (uint32_t i = 0; i < n; i++) {
		uint64_t t;
		if (leb_u(r, 32, &t) || t >= s->n_types) return DM_EINVAL;
		if (push_func(s, (uint32_t) t)) return DM_ENOMEM;
		s->n_defined++;
	}
	return 0;
}

// a funcref table is mvp, so it does not by itself set the reference types feature
static int rd_table_reftype(rd* r, dm_static* s, uint8_t* t) {
	uint32_t before = s->feat & F_REF;
	if (rd_valtype(r, s, t)) return DM_EINVAL;
	if (*t == 0x70 && !before) s->feat &= ~F_REF;
	return 0;
}

static int sec_table(rd* r, dm_static* s) {
	uint32_t n;
	if (rd_count(r, &n, 2)) return DM_EINVAL;
	for (uint32_t i = 0; i < n; i++) {
		struct wtable tb = {0, 0, 0, 0};
		uint8_t shared, is64;
		if (rd_table_reftype(r, s, &tb.reftype)) return DM_EINVAL;
		if (rd_limits(r, 0, &tb.min, &tb.max, &tb.has_max, &shared, &is64)) return DM_EINVAL;
		if (push_table(s, tb)) return DM_ENOMEM;
	}
	return 0;
}

static int sec_memory(rd* r, dm_static* s) {
	uint32_t n;
	if (rd_count(r, &n, 1)) return DM_EINVAL;
	for (uint32_t i = 0; i < n; i++) {
		struct wmem mm = {0, 0, 0, 0, 0};
		if (rd_limits(r, 1, &mm.min, &mm.max, &mm.has_max, &mm.shared, &mm.is64)) return DM_EINVAL;
		if (push_mem(s, mm)) return DM_ENOMEM;
		if (mm.is64) s->feat |= F_MEM64;
	}
	return 0;
}

static int sec_global(rd* r, dm_static* s) {
	uint32_t n;
	if (rd_count(r, &n, 3)) return DM_EINVAL;
	for (uint32_t i = 0; i < n; i++) {
		uint8_t t, mut;
		uint64_t val = 0;
		if (rd_valtype(r, s, &t) || rd_u8(r, &mut) || mut > 1) return DM_EINVAL;
		int rc = eval_const(r, s, &val);
		if (rc < 0) return rc;
		if (push_global(s, (struct wglobal){mut, rc == 0, rc == 0 ? val : 0, t == 0x7f}))
			return DM_ENOMEM;
	}
	return 0;
}

static int sec_export(rd* r, dm_static* s) {
	uint32_t n;
	if (rd_count(r, &n, 3)) return DM_EINVAL;
	s->n_exports = n;
	for (uint32_t i = 0; i < n; i++) {
		const uint8_t* nm;
		uint32_t nl;
		uint8_t kind;
		uint64_t idx;
		if (rd_name(r, &nm, &nl) || rd_u8(r, &kind) || leb_u(r, 32, &idx)) return DM_EINVAL;
		switch (kind) {
			case 0:
				if (idx >= s->n_funcs) return fail(s, "export index out of range");
				if (s->types[s->func_type[idx]].nparams == 0) {
					s->nullary_exports++;
					if (eq(nm, nl, "_start") || eq(nm, nl, "main") || eq(nm, nl, "run") ||
						eq(nm, nl, "bench") || eq(nm, nl, "benchmark"))
						s->exp_entry = 1;
				}
				if (eq(nm, nl, "_start")) s->exp_start = 1;
				if (eq(nm, nl, "_initialize")) s->exp_init = 1;
				break;
			case 1:
				if (idx >= s->n_tables) return fail(s, "export index out of range");
				break;
			case 2:
				if (idx >= s->n_mems) return fail(s, "export index out of range");
				s->exp_mem = 1;
				break;
			case 3:
				if (idx >= s->n_globals) return fail(s, "export index out of range");
				break;
			case 4:
				if (idx >= s->n_tags) return fail(s, "export index out of range");
				break;
			default: return DM_EINVAL;
		}
		mark_export(s, nm, nl);
	}
	return 0;
}

static int sec_start(rd* r, dm_static* s) {
	uint64_t f;
	if (leb_u(r, 32, &f) || f >= s->n_funcs) return fail(s, "start function out of range");
	return 0;
}

static int skip_expr_list(rd* r, dm_static* s, uint32_t n) {
	for (uint32_t i = 0; i < n; i++) {
		uint64_t v;
		if (eval_const(r, s, &v) < 0) return DM_EINVAL;
	}
	return 0;
}

static int skip_funcidx_vec(rd* r, uint32_t* n) {
	if (rd_count(r, n, 1)) return DM_EINVAL;
	for (uint32_t i = 0; i < *n; i++) {
		uint64_t x;
		if (leb_u(r, 32, &x)) return DM_EINVAL;
	}
	return 0;
}

static int sec_elem(rd* r, dm_static* s) {
	uint32_t n;
	if (rd_count(r, &n, 1)) return DM_EINVAL;
	s->n_elems = n;
	for (uint32_t i = 0; i < n; i++) {
		uint64_t flags, tab;
		uint32_t cnt;
		uint8_t t;
		if (leb_u(r, 32, &flags) || flags > 7) return fail(s, "element segment flags");
		if (flags == 2 || flags == 6) {
			if (leb_u(r, 32, &tab) || tab >= s->n_tables) return fail(s, "element table index");
		}
		if (flags == 0 || flags == 2 || flags == 4 || flags == 6) {
			uint64_t v;
			if (eval_const(r, s, &v) < 0) return DM_EINVAL;
		}
		switch (flags) {
			case 0:
			case 1:
			case 2:
			case 3:
				if (flags == 1 || flags == 2 || flags == 3) {
					if (rd_u8(r, &t) || t != 0) return DM_EINVAL;
				}
				if (skip_funcidx_vec(r, &cnt)) return DM_EINVAL;
				break;
			default:
				if (flags == 5 || flags == 6 || flags == 7) {
					if (rd_valtype(r, s, &t)) return DM_EINVAL;
				}
				if (rd_count(r, &cnt, 1) || skip_expr_list(r, s, cnt)) return DM_EINVAL;
				break;
		}
	}
	return 0;
}

static int sec_datacount(rd* r, dm_static* s) {
	s->has_datacount = 1;
	return rd_u32(r, &s->datacount) ? DM_EINVAL : 0;
}

static int sec_tag(rd* r, dm_static* s) {
	uint32_t n;
	if (rd_count(r, &n, 2)) return DM_EINVAL;
	for (uint32_t i = 0; i < n; i++) {
		uint8_t attr;
		uint64_t t;
		if (rd_u8(r, &attr) || attr != 0 || leb_u(r, 32, &t) || t >= s->n_types) return DM_EINVAL;
	}
	s->n_tags += n;
	s->feat |= F_EXC;
	return 0;
}

// #endregion

// #region code

typedef struct bctx {
	dm_static* s;
	uint64_t h;
	uint32_t key;
	int depth;
} bctx;

static void body_op(void* u, uint32_t key) {
	bctx* c = u;
	c->key = key;
	c->h = fold(c->h, key);
	c->s->opcount[key_slot(key)]++;
	c->s->ins++;
}

static void body_imm(void* u, uint64_t v, int index) {
	bctx* c = u;
	c->h = fold(c->h, index ? 0 : v);
}

// the raw hash covers the whole entry; the shape hash covers the instructions with index immediates
// zeroed, and falls back to the raw hash when a body holds an opcode this reader does not know
static int decode_body(dm_static* s, rd* b, uint64_t* raw, uint64_t* shape, int* complete) {
	bctx c = {s, FNV_OFF, 0, 0};
	rd r = *b;
	sink k = {&c, body_op, body_imm};
	uint32_t ng;
	uint64_t nloc = 0;
	*raw = fnv_bytes(FNV_OFF, b->p, (size_t) (b->end - b->p));
	*complete = 1;
	if (rd_count(&r, &ng, 2)) return fail(s, "function locals malformed");
	for (uint32_t i = 0; i < ng; i++) {
		uint32_t cnt;
		uint8_t t;
		if (rd_u32(&r, &cnt) || rd_valtype(&r, s, &t)) return fail(s, "function locals malformed");
		nloc += cnt;
		if (nloc > 50000) return fail(s, "too many locals");
	}
	for (;;) {
		int rc = read_instr(&r, s, &k);
		if (rc == 1) {
			*complete = 0;
			break;
		}
		if (rc) return fail(s, "function body malformed");
		if (c.key == 0x0b) {
			if (c.depth == 0) {
				if (r.p != r.end) return fail(s, "bytes after the function end");
				break;
			}
			c.depth--;
		}
		else if (
			c.key == 0x02 || c.key == 0x03 || c.key == 0x04 || c.key == 0x06 || c.key == 0x1f
		) {
			c.depth++;
		}
		else if (c.key == 0x18) {
			if (c.depth == 0) return fail(s, "delegate without try");
			c.depth--;
		}
	}
	*shape = *complete ? mix64(c.h) : *raw;
	if (!*complete) s->n_incomplete++;
	return 0;
}

static int sec_code(rd* r, dm_static* s) {
	uint32_t n;
	if (rd_count(r, &n, 2)) return DM_EINVAL;
	s->n_bodies = n;
	s->raw_h = malloc((size_t) (n ? n : 1) * sizeof *s->raw_h);
	s->shape_h = malloc((size_t) (n ? n : 1) * sizeof *s->shape_h);
	if (!s->raw_h || !s->shape_h) return DM_ENOMEM;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t sz;
		int complete;
		if (rd_u32(r, &sz) || sz > (uint64_t) (r->end - r->p))
			return fail(s, "code entry past end");
		rd b = {r->base, r->p, r->p + sz};
		r->p += sz;
		int rc = decode_body(s, &b, &s->raw_h[i], &s->shape_h[i], &complete);
		if (rc) return rc;
	}
	return 0;
}

static int sec_data(rd* r, dm_static* s) {
	uint32_t n;
	if (rd_count(r, &n, 1)) return DM_EINVAL;
	s->n_data = n;
	s->segs = calloc((size_t) (n ? n : 1), sizeof *s->segs);
	if (!s->segs) return DM_ENOMEM;
	for (uint32_t i = 0; i < n; i++) {
		dm_seg* g = &s->segs[i];
		uint64_t flags, mem = 0, val = 0;
		uint32_t len;
		int rc = 1;
		if (leb_u(r, 32, &flags)) return fail(s, "data segment flags");
		if (flags == 1) {
			s->data_passive++;
		}
		else if (flags == 0 || flags == 2) {
			if (flags == 2 && (leb_u(r, 32, &mem) || mem >= s->n_mems))
				return fail(s, "data memory index");
			if (flags == 0 && s->n_mems == 0) return fail(s, "data without memory");
			rc = eval_const(r, s, &val);
			if (rc < 0) return rc;
			s->data_active++;
		}
		else {
			return fail(s, "data segment flags");
		}
		if (rd_u32(r, &len) || len > (uint64_t) (r->end - r->p))
			return fail(s, "data bytes past end");
		g->mem = (uint32_t) mem;
		g->len = len;
		g->file_off = (size_t) (r->p - r->base);
		r->p += len;
		int placed = 0;
		if (flags != 1 && rc == 0) {
			uint64_t lim =
				s->mems[mem].min > (UINT64_MAX >> 16) ? UINT64_MAX : s->mems[mem].min << 16;
			placed = val <= lim && len <= lim - val;
		}
		g->placed = placed;
		g->offset = placed ? val : 0;
		s->data_bytes += len;
		if (placed)
			s->data_placed += len;
		else
			s->data_unplaced += len;
	}
	return 0;
}

// #endregion

// #region module

static int parse_section(dm_static* s, rd* sr, uint8_t id) {
	switch (id) {
		case 1: return sec_type(sr, s);
		case 2: return sec_import(sr, s);
		case 3: return sec_function(sr, s);
		case 4: return sec_table(sr, s);
		case 5: return sec_memory(sr, s);
		case 6: return sec_global(sr, s);
		case 7: return sec_export(sr, s);
		case 8: return sec_start(sr, s);
		case 9: return sec_elem(sr, s);
		case 10: return sec_code(sr, s);
		case 11: return sec_data(sr, s);
		case 12: return sec_datacount(sr, s);
		case 13: return sec_tag(sr, s);
	}
	return DM_EINVAL;
}

static int parse_module(dm_static* s, const uint8_t* buf, size_t len) {
	if (len < 8) return fail(s, "shorter than the header");
	if (memcmp(buf, "\0asm", 4)) return fail(s, "bad magic");
	if (buf[4] != 1 || buf[5] || buf[6] || buf[7]) return fail(s, "unsupported version");
	s->version = 1;
	rd top = {buf, buf + 8, buf + len};
	while (top.p < top.end) {
		uint8_t id;
		uint32_t sz;
		if (rd_u8(&top, &id) || rd_u32(&top, &sz)) return fail(s, "section header malformed");
		if (sz > (uint64_t) (top.end - top.p)) return fail(s, "section length past end");
		rd sr = {buf, top.p, top.p + sz};
		top.p += sz;
		if (id == 0) {
			if (sec_custom(&sr, s)) return fail(s, "custom section name malformed");
			continue;
		}
		if (id > 13) return fail(s, "unknown section id");
		if (s->sec_present[id]) return fail(s, "duplicate section");
		s->sec_present[id] = 1;
		s->sec_bytes[id] = sz;
		int rc = parse_section(s, &sr, id);
		if (rc) {
			char m[64];
			snprintf(m, sizeof m, "section %u malformed", (unsigned) id);
			return fail(s, m);
		}
		if (sr.p != sr.end) return fail(s, "section has trailing bytes");
	}
	if (s->n_bodies != s->n_defined) return fail(s, "function and code counts differ");
	if (s->has_datacount && s->datacount != s->n_data) return fail(s, "data count differs");
	return 0;
}

// #endregion

// #region analysis

static int cmp_u64(const void* a, const void* b) {
	uint64_t x = *(const uint64_t*) a, y = *(const uint64_t*) b;
	return (x > y) - (x < y);
}

static uint32_t uniq_u64(uint64_t* a, uint32_t n) {
	if (!n) return 0;
	uint32_t m = 1;
	for (uint32_t i = 1; i < n; i++)
		if (a[i] != a[m - 1]) a[m++] = a[i];
	return m;
}

static void pick_toolchain(dm_static* s) {
	for (int i = 0; i < 3 && !s->toolchain; i++)
		if (s->prod_hit[i]) s->toolchain = s->prod_hit[i];
	if (s->toolchain) return;
	uint32_t m = s->marks;
	if (m & (MK_EMS_IMP | MK_EMS_EXP))
		s->toolchain = "emscripten";
	else if (m & MK_WBG)
		s->toolchain = "wasm-bindgen";
	else if (m & MK_TINYGO)
		s->toolchain = "tinygo";
	else if (m & (MK_GO_MOD | MK_GO_NAME))
		s->toolchain = "go";
	else if (m & (MK_ABORT4 | MK_LIB_AS))
		s->toolchain = "assemblyscript";
	else if (m & (MK_RUST_ALLOC | MK_RUST_NAME))
		s->toolchain = "rust";
	else if (m & MK_DOTNET)
		s->toolchain = "dotnet";
	else if (m & MK_KOTLIN)
		s->toolchain = "kotlin";
	else if (m & MK_WASI)
		s->toolchain = "wasi-sdk";
	else
		s->toolchain = "unknown";
}

static void pick_alloc(dm_static* s) {
	uint32_t m = s->marks;
	if (m & MK_WEE)
		s->alloc_hint = "wee_alloc";
	else if (m & MK_EMM)
		s->alloc_hint = "emmalloc";
	else if (m & MK_MIM)
		s->alloc_hint = "mimalloc";
	else if ((m & MK_DLM) && (m & (MK_RUST_ALLOC | MK_RUST_NAME)))
		s->alloc_hint = "rust-dlmalloc";
	else if (m & MK_DLM)
		s->alloc_hint = "dlmalloc";
	else if (!strcmp(s->toolchain, "go"))
		s->alloc_hint = "go";
	else
		s->alloc_hint = "unknown";
}

static void data_stats(const uint8_t* buf, dm_static* s, double* entropy) {
	uint64_t cnt[256] = {0}, placed = 0;
	for (uint32_t i = 0; i < s->n_data; i++) {
		const dm_seg* g = &s->segs[i];
		const uint8_t* p = buf + g->file_off;
		uint64_t run = 0;
		for (uint32_t j = 0; j < g->len; j++) {
			if (p[j] == 0)
				run++;
			else {
				if (run >= 16) s->zero_runs++;
				run = 0;
			}
		}
		if (run >= 16) s->zero_runs++;
		if (g->placed) {
			for (uint32_t j = 0; j < g->len; j++) cnt[p[j]]++;
			placed += g->len;
		}
	}
	*entropy = 0;
	if (!placed) return;
	for (int c = 0; c < 256; c++) {
		if (!cnt[c]) continue;
		double pr = (double) cnt[c] / (double) placed;
		*entropy -= pr * log2(pr);
	}
}

static int zstd_feed(ZSTD_CCtx* cc, const uint8_t* p, size_t n, uint64_t* total) {
	ZSTD_inBuffer in = {p, n, 0};
	uint8_t ob[65536];
	while (in.pos < in.size) {
		ZSTD_outBuffer out = {ob, sizeof ob, 0};
		size_t rc = ZSTD_compressStream2(cc, &out, &in, ZSTD_e_continue);
		if (ZSTD_isError(rc)) return -1;
		*total += out.pos;
	}
	return 0;
}

static int zstd_finish(ZSTD_CCtx* cc, uint64_t* total) {
	ZSTD_inBuffer in = {NULL, 0, 0};
	size_t left;
	do {
		uint8_t ob[65536];
		ZSTD_outBuffer out = {ob, sizeof ob, 0};
		left = ZSTD_compressStream2(cc, &out, &in, ZSTD_e_end);
		if (ZSTD_isError(left)) return -1;
		*total += out.pos;
	} while (left != 0);
	return 0;
}

static void image_stats(const uint8_t* buf, size_t len, dm_static* s) {
	s->img.measured = 0;
	if (s->n_mems == 0) {
		s->img.measured = 1;
		return;
	}
	dm_mem m;
	dm_error e;
	if (dm_static_init_image(buf, len, s, &m, &e)) return;
	uint64_t zero = 0, data = 0, zs = 0;
	uint64_t* hs = malloc((size_t) (m.npages ? m.npages : 1) * sizeof *hs);
	ZSTD_CCtx* cc = ZSTD_createCCtx();
	int bad = !hs || !cc || ZSTD_isError(ZSTD_CCtx_setParameter(cc, ZSTD_c_compressionLevel, 1));
	for (uint32_t i = 0; i < m.npages && !bad; i++) {
		const uint8_t* p = m.pages[i];
		int nz = 0;
		if (p)
			for (uint32_t j = 0; j < DM_PAGE; j++)
				if (p[j]) {
					nz = 1;
					break;
				}
		if (!nz) {
			zero++;
			continue;
		}
		hs[data++] = fnv_bytes(FNV_OFF, p, DM_PAGE);
		if (zstd_feed(cc, p, DM_PAGE, &zs)) bad = 1;
	}
	if (!bad && zstd_finish(cc, &zs)) bad = 1;
	if (!bad) {
		qsort(hs, (size_t) data, sizeof *hs, cmp_u64);
		s->img.unique_pages = uniq_u64(hs, (uint32_t) data);
	}
	s->img.pages = m.npages;
	s->img.zero_pages = zero;
	s->img.data_pages = data;
	s->img.zstd = bad ? -1 : (int64_t) zs;
	s->img.measured = !bad;
	free(hs);
	if (cc) ZSTD_freeCCtx(cc);
	dm_mem_free(&m);
}

static double now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static void analyze_post(const uint8_t* buf, size_t len, dm_static* s) {
	if (s->n_bodies) {
		qsort(s->raw_h, s->n_bodies, sizeof *s->raw_h, cmp_u64);
		qsort(s->shape_h, s->n_bodies, sizeof *s->shape_h, cmp_u64);
	}
	s->raw_distinct = uniq_u64(s->raw_h, s->n_bodies);
	s->shape_distinct = uniq_u64(s->shape_h, s->n_bodies);
	dm_minhash_sketch(s->shape_h, s->shape_distinct, s->minhash);
	pick_toolchain(s);
	pick_alloc(s);
	double ent;
	data_stats(buf, s, &ent);
	image_stats(buf, len, s);
	s->img.entropy = ent;
}

// #endregion

// #region public api

int dm_static_analyze(const uint8_t* buf, size_t len, dm_static** out, dm_error* err) {
	double t0 = now_ms();
	dm_static* s = calloc(1, sizeof *s);
	*out = s;
	if (!s) {
		if (err) {
			err->code = DM_ENOMEM;
			snprintf(err->msg, sizeof err->msg, "out of memory");
		}
		*out = NULL;
		return DM_ENOMEM;
	}
	s->size = len;
	int rc = buf ? parse_module(s, buf, len) : fail(s, "no input");
	if (!rc) analyze_post(buf, len, s);
	s->parse_ok = rc == 0;
	s->ms = now_ms() - t0;
	if (err) {
		err->code = rc;
		snprintf(err->msg, sizeof err->msg, "%s", s->parse_error);
	}
	return rc;
}

void dm_static_free(dm_static* s) {
	if (!s) return;
	for (uint32_t i = 0; i < s->n_customs; i++) free(s->customs[i].name);
	for (uint32_t i = 0; i < s->n_mods; i++) free(s->mods[i].name);
	free(s->customs);
	free(s->mods);
	free(s->types);
	free(s->func_type);
	free(s->mems);
	free(s->tables);
	free(s->globals);
	free(s->segs);
	free(s->raw_h);
	free(s->shape_h);
	free(s);
}

const uint32_t* dm_static_minhash(const dm_static* s) {
	return s->minhash;
}

static uint64_t mem_bytes(uint64_t pages) {
	return pages > (UINT64_MAX >> 16) ? UINT64_MAX : pages << 16;
}

uint64_t dm_static_initial_memory(const dm_static* s) {
	return s->n_mems ? mem_bytes(s->mems[0].min) : 0;
}

size_t dm_static_segments(const dm_static* s, const dm_seg** segs) {
	*segs = s->segs;
	return s->n_data;
}

// the first defined mutable i32 global, when its initial value is a constant (Emscripten's
// __stack_pointer)
int dm_static_stack_pointer(const dm_static* s, uint64_t* val) {
	for (uint32_t i = s->n_global_imports; i < s->n_globals; i++) {
		const struct wglobal* g = &s->globals[i];
		if (!g->mut || !g->i32) continue;
		if (!g->const_ok) return 0;
		*val = (uint32_t) g->val;
		return 1;
	}
	return 0;
}

int dm_static_runnable(const dm_static* s, char* how, size_t how_len) {
	const char* why;
	int ok = 0;
	if (!s->parse_ok)
		why = "module did not parse";
	else if (s->exp_start && s->exp_mem && !s->n_imports_nonwasi) {
		why = "wasi command (_start, memory, wasi imports only)";
		ok = 1;
	}
	else if (s->exp_init && !s->exp_start && !s->n_imports_nonwasi) {
		why = "wasi reactor (_initialize, wasi imports only)";
		ok = 1;
	}
	else if (!s->n_imports && s->exp_mem && s->exp_entry) {
		why = "self-contained module with a nullary entry export";
		ok = 1;
	}
	else if (s->n_imports_nonwasi)
		why = "imports from outside wasi";
	else if (!s->exp_mem)
		why = "no memory export";
	else if (!s->exp_entry)
		why = "no nullary _start, main, run, bench or benchmark export";
	else
		why = "no runnable entry";
	if (how && how_len) snprintf(how, how_len, "%s", why);
	return ok;
}

int dm_static_init_image(
	const uint8_t* buf, size_t len, const dm_static* s, dm_mem* out, dm_error* err
) {
	uint64_t bytes = dm_static_initial_memory(s);
	int is64 = s->n_mems && s->mems[0].is64;
	if (!s->n_mems) bytes = 0;
	if ((!is64 && bytes > (1ULL << 32)) || (is64 && bytes > (1ULL << 34))) {
		if (err) {
			err->code = DM_ELIMIT;
			snprintf(err->msg, sizeof err->msg, "initial memory above the image limit");
		}
		return DM_ELIMIT;
	}
	if (dm_mem_init(out, bytes)) {
		if (err) {
			err->code = DM_ENOMEM;
			snprintf(err->msg, sizeof err->msg, "out of memory");
		}
		return DM_ENOMEM;
	}
	for (uint32_t i = 0; i < s->n_data; i++) {
		const dm_seg* g = &s->segs[i];
		if (!g->placed || g->mem != 0) continue;
		if (g->file_off > len || g->len > len - g->file_off) return DM_EINVAL;
		uint64_t off = g->offset;
		const uint8_t* src = buf + g->file_off;
		uint32_t n = g->len;
		if (off > bytes || n > bytes - off) continue;
		while (n) {
			uint32_t pg = (uint32_t) (off / DM_PAGE), in = (uint32_t) (off % DM_PAGE);
			uint32_t take = DM_PAGE - in < n ? DM_PAGE - in : n;
			uint8_t* p = dm_mem_page_rw(out, pg);
			if (!p) {
				dm_mem_free(out);
				if (err) {
					err->code = DM_ENOMEM;
					snprintf(err->msg, sizeof err->msg, "out of memory");
				}
				return DM_ENOMEM;
			}
			memcpy(p + in, src, take);
			off += take;
			src += take;
			n -= take;
		}
	}
	return 0;
}

// #endregion

// #region json

static void jraw(dm_buf* o, const char* p) {
	dm_buf_put(o, p, strlen(p));
}

static void jstr(dm_buf* o, const char* p, size_t n) {
	dm_buf_put(o, "\"", 1);
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char) p[i];
		if (c == '"' || c == '\\') {
			char e[2] = {'\\', (char) c};
			dm_buf_put(o, e, 2);
		}
		else if (c < 0x20 || c >= 0x7f) {
			dm_buf_printf(o, "\\u%04x", (unsigned) c);
		}
		else {
			dm_buf_put(o, &p[i], 1);
		}
	}
	dm_buf_put(o, "\"", 1);
}

static void jcs(dm_buf* o, const char* s) {
	if (s)
		jstr(o, s, strlen(s));
	else
		jraw(o, "null");
}

static void jkey(dm_buf* o, const char* k) {
	jstr(o, k, strlen(k));
	jraw(o, ":");
}

static void ju(dm_buf* o, int g, uint64_t v) {
	if (g)
		dm_buf_printf(o, "%llu", (unsigned long long) v);
	else
		jraw(o, "null");
}

static void jb(dm_buf* o, int g, int v) {
	jraw(o, !g ? "null" : v ? "true" : "false");
}

static uint32_t feature_bits(const dm_static* s) {
	uint32_t f = s->feat;
	if (s->n_mems > 1) f |= F_MULTIMEM;
	for (uint32_t i = 0; i < s->n_mems; i++) {
		if (s->mems[i].is64) f |= F_MEM64;
		if (s->mems[i].shared) f |= F_THREADS;
	}
	if (s->n_tags) f |= F_EXC;
	if (s->has_datacount) f |= F_BULK;
	for (uint32_t i = 0; i < s->n_types; i++)
		if (s->types[i].gc) f |= F_GC;
	return f;
}

static void json_top_ops(dm_buf* o, const dm_static* s, int g) {
	uint8_t picked[NSLOT] = {0};
	uint32_t top[64], nt = 0;
	for (; g && nt < 64; nt++) {
		int best = -1;
		for (uint32_t i = 0; i < NSLOT; i++)
			if (s->opcount[i] && !picked[i] && (best < 0 || s->opcount[i] > s->opcount[best]))
				best = (int) i;
		if (best < 0) break;
		picked[best] = 1;
		top[nt] = (uint32_t) best;
	}
	jraw(o, "{");
	for (uint32_t i = 0; g && i < nt; i++) {
		char name[32];
		slot_name(top[i], name, sizeof name);
		if (i) jraw(o, ",");
		jkey(o, name);
		ju(o, 1, s->opcount[top[i]]);
	}
	if (g) {
		if (nt) jraw(o, ",");
		jkey(o, "total");
		ju(o, 1, s->ins);
	}
	jraw(o, "}");
}

int dm_static_to_json(const dm_static* s, dm_buf* o) {
	int g = s->parse_ok;
	static const char* const feat_names[10] = {"simd",           "threads",   "bulk",
											   "multi_value",    "tail_call", "gc",
											   "exceptions",     "memory64",  "multi_memory",
											   "reference_types"};
	static const char* const prod_names[3] = {"language", "processed-by", "sdk"};
	uint32_t fb = feature_bits(s);
	jraw(o, "{");
	jkey(o, "sha256");
	jraw(o, "null,");
	jkey(o, "size");
	ju(o, 1, s->size);
	jraw(o, ",");
	jkey(o, "sources");
	jraw(o, "[],");
	jkey(o, "parse_ok");
	jb(o, 1, s->parse_ok);
	jraw(o, ",");
	jkey(o, "parse_error");
	if (g)
		jraw(o, "null");
	else
		jcs(o, s->parse_error);
	jraw(o, ",");
	jkey(o, "version");
	ju(o, g, s->version);
	jraw(o, ",");

	jkey(o, "sections");
	if (!g)
		jraw(o, "null");
	else {
		jraw(o, "{");
		int first = 1;
		for (int id = 1; id < 14; id++) {
			if (!s->sec_present[id]) continue;
			if (!first) jraw(o, ",");
			first = 0;
			char k[8];
			snprintf(k, sizeof k, "%d", id);
			jkey(o, k);
			ju(o, 1, s->sec_bytes[id]);
		}
		jraw(o, "}");
	}
	jraw(o, ",");

	jkey(o, "custom_sections");
	if (!g)
		jraw(o, "null");
	else {
		jraw(o, "[");
		for (uint32_t i = 0; i < s->n_customs; i++) {
			if (i) jraw(o, ",");
			jraw(o, "{");
			jkey(o, "name");
			jcs(o, s->customs[i].name);
			jraw(o, ",");
			jkey(o, "bytes");
			ju(o, 1, s->customs[i].bytes);
			jraw(o, "}");
		}
		jraw(o, "]");
	}
	jraw(o, ",");

	jkey(o, "producers");
	jraw(o, "{");
	for (int i = 0; i < 3; i++) {
		if (i) jraw(o, ",");
		jkey(o, prod_names[i]);
		if (g && s->prod_full[i][0])
			jcs(o, s->prod_full[i]);
		else
			jraw(o, "null");
	}
	jraw(o, "},");

	jkey(o, "toolchain");
	jcs(o, g ? s->toolchain : NULL);
	jraw(o, ",");
	jkey(o, "n_types");
	ju(o, g, s->n_types);
	jraw(o, ",");
	jkey(o, "n_imports");
	ju(o, g, s->n_imports);
	jraw(o, ",");
	jkey(o, "n_exports");
	ju(o, g, s->n_exports);
	jraw(o, ",");

	jkey(o, "imports_by_module");
	if (!g)
		jraw(o, "null");
	else {
		jraw(o, "{");
		for (uint32_t i = 0; i < s->n_mods; i++) {
			if (i) jraw(o, ",");
			jstr(o, s->mods[i].name, s->mods[i].len);
			jraw(o, ":");
			ju(o, 1, s->mods[i].n);
		}
		jraw(o, "}");
	}
	jraw(o, ",");

	jkey(o, "wasi");
	if (!g)
		jraw(o, "null");
	else
		jcs(o, s->exp_start ? "command" : s->exp_init ? "reactor" : "none");
	jraw(o, ",");
	jkey(o, "exports_start");
	jb(o, g, s->exp_start);
	jraw(o, ",");
	jkey(o, "n_funcs");
	ju(o, g, s->n_defined);
	jraw(o, ",");
	jkey(o, "n_func_imports");
	ju(o, g, s->n_func_imports);
	jraw(o, ",");
	jkey(o, "code_bytes");
	ju(o, g, s->sec_bytes[10]);
	jraw(o, ",");
	jkey(o, "n_bodies");
	ju(o, g, s->n_bodies);
	jraw(o, ",");
	jkey(o, "body_hash_raw");
	ju(o, g, s->raw_distinct);
	jraw(o, ",");
	jkey(o, "shape_hash_count");
	ju(o, g, s->shape_distinct);
	jraw(o, ",");
	jkey(o, "decode_complete");
	jb(o, g, s->n_incomplete == 0);
	jraw(o, ",");

	jkey(o, "opcodes");
	if (!g)
		jraw(o, "null");
	else
		json_top_ops(o, s, 1);
	jraw(o, ",");

	jkey(o, "features");
	jraw(o, "{");
	for (int i = 0; i < 10; i++) {
		if (i) jraw(o, ",");
		jkey(o, feat_names[i]);
		jb(o, g, (fb >> i) & 1);
	}
	jraw(o, "},");

	jkey(o, "memories");
	if (!g)
		jraw(o, "null");
	else {
		jraw(o, "[");
		for (uint32_t i = 0; i < s->n_mems; i++) {
			const struct wmem* m = &s->mems[i];
			if (i) jraw(o, ",");
			jraw(o, "{");
			jkey(o, "min");
			ju(o, 1, m->min);
			jraw(o, ",");
			jkey(o, "max");
			if (m->has_max)
				ju(o, 1, m->max);
			else
				jraw(o, "null");
			jraw(o, ",");
			jkey(o, "shared");
			jb(o, 1, m->shared);
			jraw(o, ",");
			jkey(o, "is64");
			jb(o, 1, m->is64);
			jraw(o, "}");
		}
		jraw(o, "]");
	}
	jraw(o, ",");

	jkey(o, "tables");
	if (!g)
		jraw(o, "null");
	else {
		jraw(o, "[");
		for (uint32_t i = 0; i < s->n_tables; i++) {
			const struct wtable* t = &s->tables[i];
			if (i) jraw(o, ",");
			jraw(o, "{");
			jkey(o, "min");
			ju(o, 1, t->min);
			jraw(o, ",");
			jkey(o, "max");
			if (t->has_max)
				ju(o, 1, t->max);
			else
				jraw(o, "null");
			jraw(o, ",");
			jkey(o, "type");
			jcs(o, t->reftype == 0x70 ? "funcref" : t->reftype == 0x6f ? "externref" : "other");
			jraw(o, "}");
		}
		jraw(o, "]");
	}
	jraw(o, ",");

	jkey(o, "globals");
	ju(o, g, s->n_globals);
	jraw(o, ",");

	jkey(o, "data");
	jraw(o, "{");
	jkey(o, "active");
	ju(o, g, s->data_active);
	jraw(o, ",");
	jkey(o, "passive");
	ju(o, g, s->data_passive);
	jraw(o, ",");
	jkey(o, "bytes");
	ju(o, g, s->data_bytes);
	jraw(o, ",");
	jkey(o, "placed_bytes");
	ju(o, g, s->data_placed);
	jraw(o, ",");
	jkey(o, "unplaced_bytes");
	ju(o, g, s->data_unplaced);
	jraw(o, ",");
	jkey(o, "zero_runs");
	ju(o, g, s->zero_runs);
	jraw(o, "},");

	int im = g && s->img.measured;
	jkey(o, "init_image");
	jraw(o, "{");
	jkey(o, "pages");
	ju(o, im, s->img.pages);
	jraw(o, ",");
	jkey(o, "zero_pages");
	ju(o, im, s->img.zero_pages);
	jraw(o, ",");
	jkey(o, "data_pages");
	ju(o, im, s->img.data_pages);
	jraw(o, ",");
	jkey(o, "unique_pages");
	ju(o, im, s->img.unique_pages);
	jraw(o, ",");
	jkey(o, "entropy_bits");
	if (im)
		dm_buf_printf(o, "%.6f", s->img.entropy);
	else
		jraw(o, "null");
	jraw(o, ",");
	jkey(o, "zstd_bytes");
	if (im && s->img.zstd >= 0)
		ju(o, 1, (uint64_t) s->img.zstd);
	else
		jraw(o, "null");
	jraw(o, "},");

	jkey(o, "alloc_hint");
	jcs(o, g ? s->alloc_hint : NULL);
	jraw(o, ",");

	jkey(o, "minhash");
	if (!g)
		jraw(o, "null");
	else {
		jraw(o, "[");
		for (int i = 0; i < NPERM; i++) {
			if (i) jraw(o, ",");
			dm_buf_printf(o, "\"%08x\"", s->minhash[i]);
		}
		jraw(o, "]");
	}
	jraw(o, ",");
	jkey(o, "family");
	jraw(o, "null,");
	jkey(o, "near_dup_of");
	jraw(o, "null,");
	jkey(o, "ms");
	if (g)
		dm_buf_printf(o, "%.3f", s->ms);
	else
		jraw(o, "null");
	jraw(o, "}");
	return 0;
}

// #endregion
