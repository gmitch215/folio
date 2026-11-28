#define _POSIX_C_SOURCE 200809L
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"
#include "instr.h"

#define MAX_SECTIONS (1u << 20)
#define MAX_LOCALS 50000u
#define MAX_BODY 7654321u // wasmparser's function size limit
#define SITE_MAX 0x7fffffffu

// #region errors and bounded reads

static int fail(dm_error* e, int code, const char* fmt, ...) __attribute__((format(printf, 3, 4)));

static int fail(dm_error* e, int code, const char* fmt, ...) {
	if (e) {
		va_list ap;
		va_start(ap, fmt);
		e->code = code;
		vsnprintf(e->msg, sizeof e->msg, fmt, ap);
		va_end(ap);
	}
	return code;
}

typedef struct cur {
	const uint8_t *p, *end;
} cur;

static int c_u8(cur* c, uint8_t* v) {
	if (c->p >= c->end) return DM_EINVAL;
	*v = *c->p++;
	return 0;
}

// unsigned LEB128, at most ceil(bits / 7) bytes, unused bits of the last byte must be zero
static int c_leb(cur* c, unsigned bits, uint64_t* out) {
	unsigned maxb = (bits + 6) / 7, shift = 0;
	uint64_t v = 0;
	for (unsigned i = 0;; i++) {
		if (c->p >= c->end || i >= maxb) return DM_EINVAL;
		uint8_t b = *c->p++;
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

static int c_u32(cur* c, uint32_t* v) {
	uint64_t x;
	if (c_leb(c, 32, &x)) return DM_EINVAL;
	*v = (uint32_t) x;
	return 0;
}

// a vector count; each element takes at least `each` bytes, so the count cannot exceed what is left
static int c_count(cur* c, uint32_t* n, size_t each) {
	if (c_u32(c, n)) return DM_EINVAL;
	if ((uint64_t) *n * each > (uint64_t) (c->end - c->p)) return DM_EINVAL;
	return 0;
}

static int c_skip(cur* c, uint64_t n) {
	if (n > (uint64_t) (c->end - c->p)) return DM_EINVAL;
	c->p += n;
	return 0;
}

static int c_name(cur* c) {
	uint32_t n;
	return c_u32(c, &n) || c_skip(c, n) ? DM_EINVAL : 0;
}

// a signed 33-bit LEB (heap type); only the length is checked
static int c_s33(cur* c) {
	for (int i = 0; i < 5; i++) {
		uint8_t b;
		if (c_u8(c, &b)) return DM_EINVAL;
		if (!(b & 0x80)) return 0;
	}
	return DM_EINVAL;
}

static int c_valtype(cur* c) {
	uint8_t b;
	if (c_u8(c, &b)) return DM_EINVAL;
	if ((b >= 0x7b && b <= 0x7f) || (b >= 0x69 && b <= 0x74)) return 0;
	if (b == 0x63 || b == 0x64) return c_s33(c);
	return DM_EINVAL;
}

// limits of a table or memory; DM_ENOTSUP for the custom page size flag
static int c_limits(cur* c, int is_mem, int* is64) {
	uint8_t f;
	uint64_t v;
	if (c_u8(c, &f)) return DM_EINVAL;
	if (is_mem && (f & 8)) return DM_ENOTSUP;
	if (is_mem ? (f & ~7u) : (f & ~5u)) return DM_EINVAL;
	*is64 = (f >> 2) & 1;
	unsigned bits = *is64 ? 64 : 32;
	if (c_leb(c, bits, &v)) return DM_EINVAL;
	if ((f & 1) && c_leb(c, bits, &v)) return DM_EINVAL;
	return 0;
}

// #endregion

// #region writers

static int put_u8(dm_buf* b, unsigned v) {
	uint8_t x = (uint8_t) v;
	return dm_buf_put(b, &x, 1);
}

static int put_uleb(dm_buf* b, uint64_t v) {
	uint8_t t[10];
	size_t n = 0;
	do {
		uint8_t x = v & 0x7f;
		v >>= 7;
		t[n++] = v ? (uint8_t) (x | 0x80) : x;
	} while (v);
	return dm_buf_put(b, t, n);
}

static int put_sleb(dm_buf* b, int64_t v) {
	uint8_t t[10];
	size_t n = 0;
	for (;;) {
		uint8_t x = v & 0x7f;
		v >>= 7;
		int done = (v == 0 && !(x & 0x40)) || (v == -1 && (x & 0x40));
		t[n++] = done ? x : (uint8_t) (x | 0x80);
		if (done) break;
	}
	return dm_buf_put(b, t, n);
}

static size_t uleb_len(uint64_t v) {
	size_t n = 1;
	while (v >>= 7) n++;
	return n;
}

// #endregion

// #region module layout

typedef struct sec {
	uint8_t id;
	size_t hdr;   // offset of the id byte
	size_t start; // first content byte
	size_t end;
} sec;

// order in a module; custom sections (id 0) go anywhere
static const uint8_t rank_of[14] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 10, 12, 13, 11, 6};

typedef struct mod {
	const uint8_t* in;
	size_t n;
	sec* secs;
	size_t nsecs, capsecs;
	const sec* byid[14];
	uint32_t ntypes;
	uint32_t* tparams;
	uint32_t nfunc_imp, nmem_imp, ndef_funcs, ndef_mems;
	uint32_t* ftype;
	int have_mem0, mem0_is64;
	const uint8_t *tbody, *fbody, *mbody; // first entry of the type, function and memory sections
} mod;

static int parse_sections(mod* m, dm_error* err) {
	cur c = {m->in + 8, m->in + m->n};
	int last = 0;
	while (c.p < c.end) {
		sec s;
		uint32_t size;
		s.hdr = (size_t) (c.p - m->in);
		if (c_u8(&c, &s.id)) return fail(err, DM_EINVAL, "truncated section id");
		if (s.id > 13) return fail(err, DM_EINVAL, "unknown section id %u", s.id);
		if (c_u32(&c, &size)) return fail(err, DM_EINVAL, "bad section size");
		if (size > (uint64_t) (c.end - c.p)) return fail(err, DM_EINVAL, "section past the end");
		s.start = (size_t) (c.p - m->in);
		s.end = s.start + size;
		c.p += size;
		if (s.id) {
			if (rank_of[s.id] <= last) return fail(err, DM_EINVAL, "section %u out of order", s.id);
			last = rank_of[s.id];
		}
		if (m->nsecs == m->capsecs) {
			if (m->capsecs >= MAX_SECTIONS) return fail(err, DM_ELIMIT, "too many sections");
			size_t nc = m->capsecs ? m->capsecs * 2 : 32;
			sec* q = realloc(m->secs, nc * sizeof *q);
			if (!q) return fail(err, DM_ENOMEM, "out of memory");
			m->secs = q;
			m->capsecs = nc;
		}
		m->secs[m->nsecs++] = s;
	}
	for (size_t i = 0; i < m->nsecs; i++)
		if (m->secs[i].id) m->byid[m->secs[i].id] = &m->secs[i];
	return 0;
}

static cur sec_cur(const mod* m, const sec* s) {
	cur c = {m->in + s->start, m->in + s->end};
	return c;
}

static int parse_types(mod* m, dm_error* err) {
	const sec* s = m->byid[1];
	if (!s) return 0;
	cur c = sec_cur(m, s);
	uint32_t n;
	if (c_count(&c, &n, 2)) return fail(err, DM_EINVAL, "bad type count");
	m->tbody = c.p;
	m->tparams = calloc(n ? n : 1, sizeof *m->tparams);
	if (!m->tparams) return fail(err, DM_ENOMEM, "out of memory");
	for (uint32_t i = 0; i < n; i++) {
		uint8_t tag;
		uint32_t np, nr;
		if (c_u8(&c, &tag)) return fail(err, DM_EINVAL, "truncated type");
		if (tag == 0x5e || tag == 0x5f || tag == 0x4e || tag == 0x4f || tag == 0x50)
			return fail(err, DM_ENOTSUP, "composite type %u is not a func type", i);
		if (tag != 0x60) return fail(err, DM_EINVAL, "bad type form 0x%02x", tag);
		if (c_count(&c, &np, 1)) return fail(err, DM_EINVAL, "bad param count");
		for (uint32_t j = 0; j < np; j++)
			if (c_valtype(&c)) return fail(err, DM_EINVAL, "bad param type");
		if (c_count(&c, &nr, 1)) return fail(err, DM_EINVAL, "bad result count");
		for (uint32_t j = 0; j < nr; j++)
			if (c_valtype(&c)) return fail(err, DM_EINVAL, "bad result type");
		m->tparams[i] = np;
	}
	if (c.p != c.end) return fail(err, DM_EINVAL, "trailing bytes in the type section");
	m->ntypes = n;
	return 0;
}

static int parse_imports(mod* m, dm_error* err) {
	const sec* s = m->byid[2];
	if (!s) return 0;
	cur c = sec_cur(m, s);
	uint32_t n;
	if (c_count(&c, &n, 4)) return fail(err, DM_EINVAL, "bad import count");
	for (uint32_t i = 0; i < n; i++) {
		uint8_t kind, b;
		uint32_t t;
		int is64, rc;
		if (c_name(&c) || c_name(&c) || c_u8(&c, &kind))
			return fail(err, DM_EINVAL, "truncated import");
		switch (kind) {
			case 0:
				if (c_u32(&c, &t) || t >= m->ntypes) return fail(err, DM_EINVAL, "bad import type");
				m->nfunc_imp++;
				break;
			case 1:
				if (c_valtype(&c)) return fail(err, DM_EINVAL, "bad table type");
				if ((rc = c_limits(&c, 0, &is64))) return fail(err, rc, "bad table limits");
				break;
			case 2:
				if ((rc = c_limits(&c, 1, &is64)))
					return fail(
						err, rc, rc == DM_ENOTSUP ? "custom page size" : "bad memory limits"
					);
				if (!m->nmem_imp) {
					m->have_mem0 = 1;
					m->mem0_is64 = is64;
				}
				m->nmem_imp++;
				break;
			case 3:
				if (c_valtype(&c) || c_u8(&c, &b) || b > 1)
					return fail(err, DM_EINVAL, "bad global");
				break;
			case 4:
				if (c_u8(&c, &b) || c_u32(&c, &t) || t >= m->ntypes)
					return fail(err, DM_EINVAL, "bad tag");
				break;
			default: return fail(err, DM_EINVAL, "bad import kind %u", kind);
		}
	}
	if (c.p != c.end) return fail(err, DM_EINVAL, "trailing bytes in the import section");
	return 0;
}

static int parse_functions(mod* m, dm_error* err) {
	const sec* s = m->byid[3];
	if (!s) return 0;
	cur c = sec_cur(m, s);
	uint32_t n;
	if (c_count(&c, &n, 1)) return fail(err, DM_EINVAL, "bad function count");
	m->fbody = c.p;
	m->ftype = calloc(n ? n : 1, sizeof *m->ftype);
	if (!m->ftype) return fail(err, DM_ENOMEM, "out of memory");
	for (uint32_t i = 0; i < n; i++)
		if (c_u32(&c, &m->ftype[i]) || m->ftype[i] >= m->ntypes)
			return fail(err, DM_EINVAL, "bad function type");
	if (c.p != c.end) return fail(err, DM_EINVAL, "trailing bytes in the function section");
	m->ndef_funcs = n;
	return 0;
}

static int parse_memories(mod* m, dm_error* err) {
	const sec* s = m->byid[5];
	if (!s) return 0;
	cur c = sec_cur(m, s);
	uint32_t n;
	if (c_count(&c, &n, 2)) return fail(err, DM_EINVAL, "bad memory count");
	m->mbody = c.p;
	for (uint32_t i = 0; i < n; i++) {
		int is64, rc;
		if ((rc = c_limits(&c, 1, &is64)))
			return fail(err, rc, rc == DM_ENOTSUP ? "custom page size" : "bad memory limits");
		if (!m->nmem_imp && !i) {
			m->have_mem0 = 1;
			m->mem0_is64 = is64;
		}
	}
	if (c.p != c.end) return fail(err, DM_EINVAL, "trailing bytes in the memory section");
	m->ndef_mems = n;
	return 0;
}

// #endregion

// #region body rewriter

enum
{
	ACT_NONE,
	ACT_SKIP,
	ACT_LOAD,
	ACT_STORE,
	ACT_FILL,
	ACT_COPY,
	ACT_INIT
};
enum
{
	VT_I32,
	VT_I64,
	VT_F32,
	VT_F64,
	VT_V128
};

typedef struct plan {
	int act;
	uint8_t bytes, vt;
	uint32_t off;
} plan;

typedef struct rw {
	dm_buf code; // rewritten bodies, each with its size
	dm_buf ex;   // the body being rewritten, without its locals
	dm_instr_site* sites;
	uint32_t nsites, capsites;
	uint32_t loads, stores, bulk, skipped;
	uint32_t cmem, helper, sample; // counter memory, page-range helper and trace sampler indices
	int ws;                        // working-set mode: bitmaps, last-access ticks, reuse histograms
	uint32_t wsf, wsbf;            // working-set access and range functions
	uint32_t base;                 // first added local of the body
	uint32_t bsites;               // instrumented sites in the body
	int has_v128;                  // the body stores a v128
	int rc;
} rw;

static const uint8_t load_w[14] = {4, 8, 4, 8, 1, 1, 2, 2, 1, 1, 2, 2, 4, 4};
static const uint8_t store_w[9] = {4, 8, 4, 8, 1, 2, 1, 2, 4};
static const uint8_t store_t[9] = {VT_I32, VT_I64, VT_F32, VT_F64, VT_I32,
								   VT_I32, VT_I64, VT_I64, VT_I64};

static int memarg(cur* c, uint32_t* mem, uint32_t* off) {
	uint32_t align;
	*mem = 0;
	*off = 0;
	if (c_u32(c, &align)) return DM_EINVAL;
	if ((align & 0x40) && c_u32(c, mem)) return DM_EINVAL;
	if (*mem == 0 && c_u32(c, off)) return DM_EINVAL;
	return 0;
}

static int make_plan(const uint8_t* ip, size_t ilen, uint32_t key, plan* pl) {
	cur c = {ip + 1, ip + ilen};
	uint32_t pre = key >> 16, sub = key & 0xffff, mem = 0, mem2 = 0, skip;
	memset(pl, 0, sizeof *pl);
	if (pre && c_u32(&c, &skip)) return DM_EINVAL;
	if (!pre && key >= 0x28 && key <= 0x35) {
		pl->act = ACT_LOAD;
		pl->bytes = load_w[key - 0x28];
	}
	else if (!pre && key >= 0x36 && key <= 0x3e) {
		pl->act = ACT_STORE;
		pl->bytes = store_w[key - 0x36];
		pl->vt = store_t[key - 0x36];
	}
	else if (pre == 0xfd) {
		if (sub <= 10 || sub == 92 || sub == 93) {
			pl->act = ACT_LOAD;
			pl->bytes = sub == 0                ? 16
						: sub <= 6              ? 8
						: sub == 7              ? 1
						: sub == 8              ? 2
						: sub == 9 || sub == 92 ? 4
												: 8;
		}
		else if (sub == 11) {
			pl->act = ACT_STORE;
			pl->bytes = 16;
			pl->vt = VT_V128;
		}
		else if (sub >= 84 && sub <= 91) {
			pl->act = ACT_SKIP;
		}
	}
	else if (pre == 0xfe) {
		if (sub <= 2 || (sub >= 0x10 && sub <= 0x4e)) pl->act = ACT_SKIP;
	}
	else if (pre == 0xfc) {
		if (sub == 11) {
			if (c_u32(&c, &mem)) return DM_EINVAL;
			pl->act = mem ? ACT_SKIP : ACT_FILL;
		}
		else if (sub == 10) {
			if (c_u32(&c, &mem) || c_u32(&c, &mem2)) return DM_EINVAL;
			pl->act = mem || mem2 ? ACT_SKIP : ACT_COPY;
		}
		else if (sub == 8) {
			if (c_u32(&c, &skip) || c_u32(&c, &mem)) return DM_EINVAL;
			pl->act = mem ? ACT_SKIP : ACT_INIT;
		}
	}
	if (pl->act == ACT_LOAD || pl->act == ACT_STORE) {
		if (memarg(&c, &mem, &pl->off)) return DM_EINVAL;
		if (mem) pl->act = ACT_SKIP;
	}
	return 0;
}

static void eb(rw* w, unsigned b) {
	if (!w->rc) w->rc = put_u8(&w->ex, b);
}

static void eu(rw* w, uint64_t v) {
	if (!w->rc) w->rc = put_uleb(&w->ex, v);
}

static void ecopy(rw* w, const uint8_t* p, size_t n) {
	if (!w->rc && n) w->rc = dm_buf_put(&w->ex, p, n);
}

static void lget(rw* w, uint32_t i) {
	eb(w, 0x20);
	eu(w, i);
}

static void lset(rw* w, uint32_t i) {
	eb(w, 0x21);
	eu(w, i);
}

static void ltee(rw* w, uint32_t i) {
	eb(w, 0x22);
	eu(w, i);
}

static void iconst(rw* w, uint32_t v) {
	eb(w, 0x41);
	if (!w->rc) w->rc = put_sleb(&w->ex, (int32_t) v);
}

// i64 load or store on the counter memory (align 8, memory index explicit)
static void cmem_i64(rw* w, unsigned op, uint32_t off) {
	eb(w, op);
	eb(w, 0x43);
	eu(w, w->cmem);
	eu(w, off);
}

// the page counter of local a plus off, in the table at tab, goes up by one
static void count_page(rw* w, uint32_t off, uint32_t tab) {
	uint32_t a = w->base, c = w->base + 1;
	lget(w, a);
	if (off) {
		iconst(w, off);
		eb(w, 0x6a);
	}
	iconst(w, 12);
	eb(w, 0x76);
	iconst(w, 3);
	eb(w, 0x74);
	ltee(w, c);
	lget(w, c);
	cmem_i64(w, 0x29, tab);
	eb(w, 0x42);
	eb(w, 1);
	eb(w, 0x7c);
	cmem_i64(w, 0x37, tab);
}

static void count_site(rw* w, uint32_t idx) {
	uint32_t at = DM_INSTR_SITES + 8u * (idx < DM_INSTR_SITE_CAP ? idx : DM_INSTR_SITE_CAP);
	iconst(w, 0);
	iconst(w, 0);
	cmem_i64(w, 0x29, at);
	eb(w, 0x42);
	eb(w, 1);
	eb(w, 0x7c);
	cmem_i64(w, 0x37, at);
}

static void touch(rw* w, uint32_t addr, uint32_t len, uint32_t tab) {
	lget(w, addr);
	lget(w, len);
	iconst(w, tab);
	eb(w, 0x10);
	eu(w, w->helper);
}

// counts the access and, on every SAMPLE_EVERY-th one, passes its page to $sample
// base + 1 holds the page's byte offset in its table; shifted, it is the page id
static void sample_access(rw* w, int store) {
	iconst(w, 0);
	iconst(w, 0);
	cmem_i64(w, 0x29, DM_INSTR_TICK);
	eb(w, 0x42);
	eb(w, 1);
	eb(w, 0x7c);
	cmem_i64(w, 0x37, DM_INSTR_TICK);
	iconst(w, 0);
	cmem_i64(w, 0x29, DM_INSTR_TICK);
	eb(w, 0x42);
	if (!w->rc) w->rc = put_sleb(&w->ex, DM_INSTR_SAMPLE_EVERY - 1);
	eb(w, 0x83);
	eb(w, 0x50);
	eb(w, 0x04);
	eb(w, 0x40);
	lget(w, w->base + 1);
	iconst(w, 3);
	eb(w, 0x76);
	if (store) {
		iconst(w, 0x80000000u);
		eb(w, 0x72);
	}
	eb(w, 0x10);
	eu(w, w->sample);
	eb(w, 0x0b);
}

static int add_site(rw* w, uint32_t func, uint32_t off, int kind, uint8_t bytes, uint32_t* idx) {
	if (w->nsites >= SITE_MAX) return DM_ELIMIT;
	if (w->nsites == w->capsites) {
		uint32_t nc = w->capsites ? w->capsites * 2 : 1024;
		dm_instr_site* q = realloc(w->sites, (size_t) nc * sizeof *q);
		if (!q) return DM_ENOMEM;
		w->sites = q;
		w->capsites = nc;
	}
	dm_instr_site* s = &w->sites[w->nsites];
	s->func = func;
	s->off = off;
	s->kind = (uint8_t) kind;
	s->bytes = bytes;
	*idx = w->nsites++;
	return 0;
}

// working-set note of one access: the address in local a plus off, width bytes
static void ws_access(rw* w, uint32_t off, uint32_t bytes) {
	lget(w, w->base);
	if (off) {
		iconst(w, off);
		eb(w, 0x6a);
	}
	iconst(w, bytes);
	eb(w, 0x10);
	eu(w, w->wsf);
}

// working-set note of a bulk range: address and length in two locals
static void ws_range(rw* w, uint32_t addr, uint32_t len) {
	lget(w, addr);
	lget(w, len);
	eb(w, 0x10);
	eu(w, w->wsbf);
}

// the code run before the original instruction, which the caller copies after it
static int emit_pre(rw* w, const plan* pl, uint32_t func, uint32_t file_off) {
	uint32_t a = w->base, p0 = w->base + 2, p1 = w->base + 3, p2 = w->base + 4, site;
	int kind = pl->act == ACT_LOAD    ? DM_SITE_LOAD
			   : pl->act == ACT_STORE ? DM_SITE_STORE
			   : pl->act == ACT_FILL  ? DM_SITE_FILL
			   : pl->act == ACT_COPY  ? DM_SITE_COPY
									  : DM_SITE_INIT;
	int rc = add_site(w, func, file_off, kind, pl->act <= ACT_STORE ? pl->bytes : 0, &site);
	if (rc) return rc;
	w->bsites++;
	switch (pl->act) {
		case ACT_LOAD:
			w->loads++;
			ltee(w, a);
			count_page(w, pl->off, DM_INSTR_READS);
			count_site(w, site);
			sample_access(w, 0);
			if (w->ws) ws_access(w, pl->off, pl->bytes);
			break;
		case ACT_STORE: {
			uint32_t tv = pl->vt == VT_I32 ? p0 : w->base + 4 + pl->vt;
			w->stores++;
			if (pl->vt == VT_V128) w->has_v128 = 1;
			lset(w, tv);
			ltee(w, a);
			count_page(w, pl->off, DM_INSTR_WRITES);
			count_site(w, site);
			sample_access(w, 1);
			if (w->ws) ws_access(w, pl->off, pl->bytes);
			lget(w, tv);
			break;
		}
		default:
			w->bulk++;
			lset(w, p2);
			lset(w, p1);
			lset(w, p0);
			if (pl->act == ACT_COPY) touch(w, p1, p2, DM_INSTR_READS);
			touch(w, p0, p2, DM_INSTR_WRITES);
			count_site(w, site);
			if (w->ws) {
				if (pl->act == ACT_COPY) ws_range(w, p1, p2);
				ws_range(w, p0, p2);
			}
			lget(w, p0);
			lget(w, p1);
			lget(w, p2);
			break;
	}
	return w->rc;
}

// locals added after a body's own: five i32, i64, f32, f64 and, for a v128 store, v128
static int rewrite_body(
	rw* w, const uint8_t* in, const uint8_t* body, size_t blen, uint32_t nparams, uint32_t func
) {
	cur c = {body, body + blen};
	uint32_t ng;
	uint64_t total = 0;
	if (c_count(&c, &ng, 2)) return DM_EINVAL;
	const uint8_t* gstart = c.p;
	for (uint32_t i = 0; i < ng; i++) {
		uint32_t cnt;
		if (c_u32(&c, &cnt) || c_valtype(&c)) return DM_EINVAL;
		total += cnt;
	}
	const uint8_t *gend = c.p, *end = body + blen;
	if (total + nparams + 9 > MAX_LOCALS) {
		// only a body that needs the new locals is refused
		w->base = 0xffffffffu;
	}
	else {
		w->base = nparams + (uint32_t) total;
	}
	w->ex.n = 0;
	w->bsites = 0;
	w->has_v128 = 0;
	w->rc = 0;
	const uint8_t *run = gend, *ip = gend;
	while (ip < end) {
		size_t len;
		uint32_t key;
		plan pl;
		int rc = dm_wasm_instr_len(ip, (size_t) (end - ip), &len, &key);
		if (rc) return rc;
		if ((rc = make_plan(ip, len, key, &pl))) return rc;
		if (pl.act == ACT_SKIP) {
			w->skipped++;
		}
		else if (pl.act != ACT_NONE) {
			if (w->base == 0xffffffffu) return DM_ELIMIT;
			ecopy(w, run, (size_t) (ip - run));
			run = ip;
			if ((rc = emit_pre(w, &pl, func, (uint32_t) (ip - in)))) return rc;
		}
		ip += len;
	}
	ecopy(w, run, (size_t) (end - run));
	if (w->rc) return w->rc;

	if (!w->bsites) {
		if (put_uleb(&w->code, blen) || dm_buf_put(&w->code, body, blen)) return DM_ENOMEM;
		return 0;
	}
	static const uint8_t add[10] = {5, 0x7f, 1, 0x7e, 1, 0x7d, 1, 0x7c, 1, 0x7b};
	size_t addn = w->has_v128 ? 10 : 8, addg = w->has_v128 ? 5 : 4;
	size_t gbytes = (size_t) (gend - gstart);
	size_t size = uleb_len(ng + addg) + gbytes + addn + w->ex.n;
	if (size > MAX_BODY) return DM_ELIMIT;
	if (put_uleb(&w->code, size) || put_uleb(&w->code, ng + addg) ||
		dm_buf_put(&w->code, gstart, gbytes) || dm_buf_put(&w->code, add, addn) ||
		dm_buf_put(&w->code, w->ex.p, w->ex.n))
		return DM_ENOMEM;
	return 0;
}

// #endregion

// #region helper function

// $touch(addr, len, table): +1 on every page counter of [addr, addr + len) in the table at byte
// offset `table`; the last page clamps to 0xFFFFF when addr + len - 1 wraps
static int put_helper(dm_buf* b, uint32_t cmem) {
	static const uint8_t a[] = {0x01, 0x03, 0x7f, 0x20, 0x01, 0x45, 0x04, 0x40, 0x0f, 0x0b, 0x20,
								0x00, 0x20, 0x01, 0x41, 0x01, 0x6b, 0x6a, 0x22, 0x04, 0x20, 0x00,
								0x49, 0x04, 0x7f, 0x41, 0xff, 0xff, 0x3f, 0x05, 0x20, 0x04, 0x41,
								0x0c, 0x76, 0x0b, 0x21, 0x04, 0x20, 0x00, 0x41, 0x0c, 0x76, 0x21,
								0x03, 0x03, 0x40, 0x20, 0x02, 0x20, 0x03, 0x41, 0x03, 0x74, 0x6a,
								0x22, 0x05, 0x20, 0x05, 0x29, 0x43};
	static const uint8_t m[] = {0x00, 0x42, 0x01, 0x7c, 0x37, 0x43};
	static const uint8_t z[] = {0x00, 0x20, 0x03, 0x41, 0x01, 0x6a, 0x22, 0x03,
								0x20, 0x04, 0x4d, 0x0d, 0x00, 0x0b, 0x0b};
	size_t size = sizeof a + sizeof m + sizeof z + 2 * uleb_len(cmem);
	if (put_uleb(b, size) || dm_buf_put(b, a, sizeof a) || put_uleb(b, cmem) ||
		dm_buf_put(b, m, sizeof m) || put_uleb(b, cmem) || dm_buf_put(b, z, sizeof z))
		return DM_ENOMEM;
	return 0;
}

// #endregion

// #region assembly

// $sample(page): the page goes to the trace at the running index (the head), then the head goes up;
// the ring keeps the last TRACE_CAP samples
static int put_sample(dm_buf* b, uint32_t cmem) {
	static const uint8_t a[] = {0x01, 0x01, 0x7e, 0x41, 0x00, 0x29, 0x43};
	static const uint8_t c[] = {0x22, 0x01, 0xa7, 0x41};
	static const uint8_t d[] = {0x71, 0x41, 0x02, 0x74, 0x20, 0x00, 0x36, 0x42};
	static const uint8_t e[] = {0x41, 0x00, 0x20, 0x01, 0x42, 0x01, 0x7c, 0x37, 0x43};
	dm_buf f = {0};
	int rc = dm_buf_put(&f, a, sizeof a) || put_uleb(&f, cmem) || put_uleb(&f, DM_INSTR_HEAD) ||
			 dm_buf_put(&f, c, sizeof c) || put_sleb(&f, DM_INSTR_TRACE_CAP - 1) ||
			 dm_buf_put(&f, d, sizeof d) || put_uleb(&f, cmem) || put_uleb(&f, DM_INSTR_TRACE) ||
			 dm_buf_put(&f, e, sizeof e) || put_uleb(&f, cmem) || put_uleb(&f, DM_INSTR_HEAD) ||
			 put_u8(&f, 0x0b);
	if (!rc) rc = put_uleb(b, f.n) || dm_buf_put(b, f.p, f.n);
	dm_buf_free(&f);
	return rc ? DM_ENOMEM : 0;
}

// #region working-set functions

typedef struct hb {
	dm_buf b;
	uint32_t cmem;
	int rc;
} hb;

static void hbyte(hb* h, unsigned v) {
	if (!h->rc) h->rc = put_u8(&h->b, v);
}

static void huleb(hb* h, uint64_t v) {
	if (!h->rc) h->rc = put_uleb(&h->b, v);
}

static void hc32(hb* h, uint32_t v) {
	hbyte(h, 0x41);
	if (!h->rc) h->rc = put_sleb(&h->b, (int32_t) v);
}

static void hc64(hb* h, int64_t v) {
	hbyte(h, 0x42);
	if (!h->rc) h->rc = put_sleb(&h->b, v);
}

static void hloc(hb* h, unsigned op, uint32_t i) {
	hbyte(h, op);
	huleb(h, i);
}

// a load or store on the counter memory: opcode, alignment with the memory-index flag, memory,
// offset
static void hmem(hb* h, unsigned op, unsigned align, uint32_t off) {
	hbyte(h, op);
	hbyte(h, 0x40 | align);
	huleb(h, h->cmem);
	huleb(h, off);
}

static void hld64(hb* h, uint32_t off) {
	hmem(h, 0x29, 3, off);
}
static void hst64(hb* h, uint32_t off) {
	hmem(h, 0x37, 3, off);
}
static void hld32(hb* h, uint32_t off) {
	hmem(h, 0x28, 2, off);
}
static void hst32(hb* h, uint32_t off) {
	hmem(h, 0x36, 2, off);
}

static void hcall(hb* h, uint32_t f) {
	hbyte(h, 0x10);
	huleb(h, f);
}

// appends the body (locals, code, end) to the code section with its size
static int hflush(hb* h, dm_buf* b) {
	hbyte(h, 0x0b);
	int rc = h->rc || put_uleb(b, h->b.n) || dm_buf_put(b, h->b.p, h->b.n);
	dm_buf_free(&h->b);
	h->b.n = 0;
	return rc ? DM_ENOMEM : 0;
}

// $setbit(idx, base): bit idx of the bitmap at byte offset base is set
static int put_setbit(dm_buf* b, uint32_t cmem) {
	hb h = {.cmem = cmem};
	hbyte(&h, 1);
	hbyte(&h, 1);
	hbyte(&h, 0x7f); // local 2: the word address
	hloc(&h, 0x20, 0);
	hc32(&h, 5);
	hbyte(&h, 0x76);
	hc32(&h, 2);
	hbyte(&h, 0x74);
	hloc(&h, 0x20, 1);
	hbyte(&h, 0x6a);
	hloc(&h, 0x22, 2);
	hloc(&h, 0x20, 2);
	hld32(&h, 0);
	hc32(&h, 1);
	hloc(&h, 0x20, 0);
	hbyte(&h, 0x74);
	hbyte(&h, 0x72);
	hst32(&h, 0);
	return hflush(&h, b);
}

// $datum(idx, table, hist): the tick of the access goes into the table of last-access ticks at idx;
// the gap to the previous tick goes into the reuse histogram at hist, a first access into the
// histogram after it
static int put_datum(dm_buf* b, uint32_t cmem) {
	hb h = {.cmem = cmem};
	// locals: 3 tick, 4 last, 6 value (i64); 5 table slot, 7 histogram (i32)
	hbyte(&h, 5);
	hbyte(&h, 1);
	hbyte(&h, 0x7e);
	hbyte(&h, 1);
	hbyte(&h, 0x7e);
	hbyte(&h, 1);
	hbyte(&h, 0x7f);
	hbyte(&h, 1);
	hbyte(&h, 0x7e);
	hbyte(&h, 1);
	hbyte(&h, 0x7f);
	hc32(&h, 0);
	hld64(&h, DM_WS_TICK);
	hloc(&h, 0x21, 3);
	hloc(&h, 0x20, 0);
	hc32(&h, 3);
	hbyte(&h, 0x74);
	hloc(&h, 0x20, 1);
	hbyte(&h, 0x6a);
	hloc(&h, 0x21, 5);
	hloc(&h, 0x20, 5);
	hld64(&h, 0);
	hloc(&h, 0x21, 4);
	hloc(&h, 0x20, 5);
	hloc(&h, 0x20, 3);
	hst64(&h, 0);
	hloc(&h, 0x20, 4);
	hbyte(&h, 0x50); // i64.eqz: never accessed before
	hbyte(&h, 0x04);
	hbyte(&h, 0x40);
	hloc(&h, 0x20, 3);
	hloc(&h, 0x21, 6);
	hloc(&h, 0x20, 2);
	hc32(&h, DM_WS_HIST_SIZE);
	hbyte(&h, 0x6a);
	hloc(&h, 0x21, 7);
	hbyte(&h, 0x05);
	hloc(&h, 0x20, 3);
	hloc(&h, 0x20, 4);
	hbyte(&h, 0x7d);
	hloc(&h, 0x21, 6);
	hloc(&h, 0x20, 2);
	hloc(&h, 0x21, 7);
	hbyte(&h, 0x0b);
	// a zero gap (a bulk op revisiting a page at one tick) adds nothing
	hloc(&h, 0x20, 6);
	hbyte(&h, 0x50);
	hbyte(&h, 0x45);
	hbyte(&h, 0x04);
	hbyte(&h, 0x40);
	hloc(&h, 0x20, 7);
	hc32(&h, 63);
	hloc(&h, 0x20, 6);
	hbyte(&h, 0x79); // i64.clz
	hbyte(&h, 0xa7);
	hbyte(&h, 0x6b);
	hc32(&h, 4);
	hbyte(&h, 0x74);
	hbyte(&h, 0x6a);
	hloc(&h, 0x21, 5);
	hloc(&h, 0x20, 5);
	hloc(&h, 0x20, 5);
	hld64(&h, 0);
	hc64(&h, 1);
	hbyte(&h, 0x7c);
	hst64(&h, 0);
	hloc(&h, 0x20, 5);
	hloc(&h, 0x20, 5);
	hld64(&h, 8);
	hloc(&h, 0x20, 6);
	hbyte(&h, 0x7c);
	hst64(&h, 8);
	hbyte(&h, 0x0b);
	return hflush(&h, b);
}

// $ws(ea, w): an access of w bytes at ea; page and line bits of its first and last byte, then the
// last-access tick and histograms of the page and the 64 KiB block of its first byte
static int put_ws(dm_buf* b, uint32_t cmem, uint32_t setbit, uint32_t datum) {
	hb h = {.cmem = cmem};
	hbyte(&h, 1);
	hbyte(&h, 1);
	hbyte(&h, 0x7f); // local 2: the last byte
	hloc(&h, 0x20, 0);
	hloc(&h, 0x20, 1);
	hbyte(&h, 0x6a);
	hc32(&h, 1);
	hbyte(&h, 0x6b);
	hloc(&h, 0x21, 2);
	for (int k = 0; k < 4; k++) {
		hloc(&h, 0x20, k & 1 ? 2 : 0);
		hc32(&h, k < 2 ? 12 : 6);
		hbyte(&h, 0x76);
		hc32(&h, k < 2 ? DM_WS_PAGEBITS : DM_WS_LINEBITS);
		hcall(&h, setbit);
	}
	hloc(&h, 0x20, 0);
	hc32(&h, 12);
	hbyte(&h, 0x76);
	hc32(&h, DM_WS_PAGETICK);
	hc32(&h, DM_WS_HIST_PAGE);
	hcall(&h, datum);
	hloc(&h, 0x20, 0);
	hc32(&h, 16);
	hbyte(&h, 0x76);
	hc32(&h, DM_WS_BLOCKTICK);
	hc32(&h, DM_WS_HIST_BLOCK);
	hcall(&h, datum);
	return hflush(&h, b);
}

// $wsa(ea, w): one tick, then the access
static int put_wsa(dm_buf* b, uint32_t cmem, uint32_t ws) {
	hb h = {.cmem = cmem};
	hbyte(&h, 0);
	hc32(&h, 0);
	hc32(&h, 0);
	hld64(&h, DM_WS_TICK);
	hc64(&h, 1);
	hbyte(&h, 0x7c);
	hst64(&h, DM_WS_TICK);
	hloc(&h, 0x20, 0);
	hloc(&h, 0x20, 1);
	hcall(&h, ws);
	return hflush(&h, b);
}

// $wsb(addr, len): one tick for the range, then every line of it as a one-byte access
static int put_wsb(dm_buf* b, uint32_t cmem, uint32_t ws) {
	hb h = {.cmem = cmem};
	hbyte(&h, 1);
	hbyte(&h, 3);
	hbyte(&h, 0x7f); // locals 2 last byte, 3 line, 4 last line
	hloc(&h, 0x20, 1);
	hbyte(&h, 0x45);
	hbyte(&h, 0x04);
	hbyte(&h, 0x40);
	hbyte(&h, 0x0f);
	hbyte(&h, 0x0b);
	hc32(&h, 0);
	hc32(&h, 0);
	hld64(&h, DM_WS_TICK);
	hc64(&h, 1);
	hbyte(&h, 0x7c);
	hst64(&h, DM_WS_TICK);
	hloc(&h, 0x20, 0);
	hloc(&h, 0x20, 1);
	hbyte(&h, 0x6a);
	hc32(&h, 1);
	hbyte(&h, 0x6b);
	hloc(&h, 0x22, 2);
	hloc(&h, 0x20, 0);
	hbyte(&h, 0x49);
	hbyte(&h, 0x04);
	hbyte(&h, 0x40);
	hc32(&h, 0xffffffffu);
	hloc(&h, 0x21, 2);
	hbyte(&h, 0x0b);
	hloc(&h, 0x20, 0);
	hc32(&h, 6);
	hbyte(&h, 0x76);
	hloc(&h, 0x21, 3);
	hloc(&h, 0x20, 2);
	hc32(&h, 6);
	hbyte(&h, 0x76);
	hloc(&h, 0x21, 4);
	hbyte(&h, 0x03);
	hbyte(&h, 0x40);
	hloc(&h, 0x20, 3);
	hc32(&h, 6);
	hbyte(&h, 0x74);
	hc32(&h, 1);
	hcall(&h, ws);
	hloc(&h, 0x20, 3);
	hc32(&h, 1);
	hbyte(&h, 0x6a);
	hloc(&h, 0x22, 3);
	hloc(&h, 0x20, 4);
	hbyte(&h, 0x4d);
	hbyte(&h, 0x0d);
	hbyte(&h, 0);
	hbyte(&h, 0x0b);
	return hflush(&h, b);
}

// #endregion

// the counter header (u64 sites, u64 sites past the cap, u64 layout flag), then the module's own
// start function
static int put_start(
	dm_buf* b, uint32_t cmem, uint32_t nsites, uint32_t past, int ws, int has_old, uint32_t old
) {
	dm_buf f = {0};
	int rc = put_u8(&f, 0) || put_u8(&f, 0x41) || put_u8(&f, 0) || put_u8(&f, 0x42) ||
			 put_sleb(&f, nsites) || put_u8(&f, 0x37) || put_u8(&f, 0x43) || put_uleb(&f, cmem) ||
			 put_uleb(&f, DM_INSTR_HDR) || put_u8(&f, 0x41) || put_u8(&f, 0) || put_u8(&f, 0x42) ||
			 put_sleb(&f, past) || put_u8(&f, 0x37) || put_u8(&f, 0x43) || put_uleb(&f, cmem) ||
			 put_uleb(&f, DM_INSTR_HDR + 8);
	if (!rc && ws)
		rc = put_u8(&f, 0x41) || put_u8(&f, 0) || put_u8(&f, 0x42) || put_sleb(&f, 1) ||
			 put_u8(&f, 0x37) || put_u8(&f, 0x43) || put_uleb(&f, cmem) ||
			 put_uleb(&f, DM_INSTR_WS_FLAG);
	rc = rc || (has_old && (put_u8(&f, 0x10) || put_uleb(&f, old))) || put_u8(&f, 0x0b);
	if (!rc) rc = put_uleb(b, f.n) || dm_buf_put(b, f.p, f.n);
	dm_buf_free(&f);
	return rc ? DM_ENOMEM : 0;
}

static const uint8_t sample_type[] = {0x60, 0x01, 0x7f, 0x00};
static const uint8_t helper_type[] = {0x60, 0x03, 0x7f, 0x7f, 0x7f, 0x00};
static const uint8_t void_type[] = {0x60, 0x00, 0x00};
static const uint8_t pair_type[] = {0x60, 0x02, 0x7f, 0x7f, 0x00};

static int put_section(dm_buf* o, unsigned id, const dm_buf* content) {
	if (put_u8(o, id) || put_uleb(o, content->n)) return DM_ENOMEM;
	return content->n ? dm_buf_put(o, content->p, content->n) : 0;
}

static void free_all(mod* m, rw* w, dm_buf* sb) {
	free(m->secs);
	free(m->tparams);
	free(m->ftype);
	dm_buf_free(&w->code);
	dm_buf_free(&w->ex);
	free(w->sites);
	for (int i = 0; i < 14; i++) dm_buf_free(&sb[i]);
}

int dm_wasm_instrument_access_opts(
	const uint8_t* in, size_t n, dm_buf* out, dm_instr_info* info, const dm_instr_opts* opts,
	dm_error* err
) {
	static const uint8_t magic[8] = {0, 'a', 's', 'm', 1, 0, 0, 0};
	mod m;
	rw w;
	dm_buf sb[14]; // new contents of the sections that change, by section id
	int created[14] = {0};
	int rc = 0;
	memset(&m, 0, sizeof m);
	memset(&w, 0, sizeof w);
	memset(sb, 0, sizeof sb);
	memset(info, 0, sizeof *info);
	m.in = in;
	m.n = n;
	if (n >= 0xffffffffull) return fail(err, DM_ELIMIT, "module of %zu bytes is too large", n);
	if (n < 8 || memcmp(in, magic, 8)) return fail(err, DM_EINVAL, "not a wasm module");

	if ((rc = parse_sections(&m, err)) || (rc = parse_types(&m, err)) ||
		(rc = parse_imports(&m, err)) || (rc = parse_functions(&m, err)) ||
		(rc = parse_memories(&m, err)))
		goto done;
	if (!m.have_mem0) {
		rc = fail(err, DM_ENOTSUP, "module has no memory 0");
		goto done;
	}
	if (m.mem0_is64) {
		rc = fail(err, DM_ENOTSUP, "memory 0 is 64-bit");
		goto done;
	}
	if ((uint64_t) m.nfunc_imp + m.ndef_funcs >= 0xffffffffull ||
		(uint64_t) m.nmem_imp + m.ndef_mems >= 0xffffffffull || m.ntypes >= 0xffffffffu) {
		rc = fail(err, DM_ELIMIT, "index space too large");
		goto done;
	}
	w.cmem = m.nmem_imp + m.ndef_mems;
	w.helper = m.nfunc_imp + m.ndef_funcs;
	w.sample = w.helper + 1;
	w.ws = opts && opts->ws;
	w.wsf = w.helper + 2;              // $wsa
	w.wsbf = w.helper + 3;             // $wsb
	const uint32_t nws = w.ws ? 5 : 0; // after the sampler: wsa, wsb, ws, setbit, datum

	// code section
	const sec* cs = m.byid[10];
	if (!cs && m.ndef_funcs) {
		rc = fail(err, DM_EINVAL, "function section without a code section");
		goto done;
	}
	if (cs) {
		cur c = sec_cur(&m, cs);
		uint32_t cnt;
		if (c_count(&c, &cnt, 1) || cnt != m.ndef_funcs) {
			rc = fail(err, DM_EINVAL, "code count differs from the function count");
			goto done;
		}
		for (uint32_t i = 0; i < cnt; i++) {
			uint32_t size;
			if (c_u32(&c, &size) || size > (uint64_t) (c.end - c.p)) {
				rc = fail(err, DM_EINVAL, "bad body size in function %u", m.nfunc_imp + i);
				goto done;
			}
			rc = rewrite_body(&w, in, c.p, size, m.tparams[m.ftype[i]], m.nfunc_imp + i);
			if (rc) {
				fail(
					err, rc,
					rc == DM_ENOTSUP  ? "unknown opcode in function %u"
					: rc == DM_ELIMIT ? "limit hit in function %u"
					: rc == DM_ENOMEM ? "out of memory in function %u"
									  : "malformed body of function %u",
					m.nfunc_imp + i
				);
				goto done;
			}
			c.p += size;
		}
		if (c.p != c.end) {
			rc = fail(err, DM_EINVAL, "trailing bytes in the code section");
			goto done;
		}
	}
	if (w.rc) {
		rc = fail(err, w.rc, "out of memory");
		goto done;
	}

	uint32_t pages = w.ws ? DM_WS_PAGES : DM_INSTR_PAGES;
	int hdr = w.nsites > 0;
	const uint32_t ntw = w.ws ? 2 : 0; // pair and triple types

	// new section contents
	const sec* s;
	dm_buf* b;
	b = &sb[1];
	if ((s = m.byid[1])) {
		rc = put_uleb(b, (uint64_t) m.ntypes + 2 + ntw + hdr) ||
			 dm_buf_put(b, m.tbody, (size_t) (m.in + s->end - m.tbody));
	}
	else {
		created[1] = 1;
		rc = put_uleb(b, 2 + ntw + hdr);
	}
	rc = rc || dm_buf_put(b, helper_type, sizeof helper_type) ||
		 dm_buf_put(b, sample_type, sizeof sample_type) ||
		 (w.ws && (dm_buf_put(b, pair_type, sizeof pair_type) ||
				   dm_buf_put(b, helper_type, sizeof helper_type))) ||
		 (hdr && dm_buf_put(b, void_type, sizeof void_type));

	b = &sb[3];
	if ((s = m.byid[3])) {
		rc = rc || put_uleb(b, (uint64_t) m.ndef_funcs + 2 + nws + hdr) ||
			 dm_buf_put(b, m.fbody, (size_t) (m.in + s->end - m.fbody));
	}
	else {
		created[3] = 1;
		rc = rc || put_uleb(b, 2 + nws + hdr);
	}
	rc = rc || put_uleb(b, m.ntypes) || put_uleb(b, m.ntypes + 1);
	if (w.ws)
		rc = rc || put_uleb(b, m.ntypes + 2) || put_uleb(b, m.ntypes + 2) ||
			 put_uleb(b, m.ntypes + 2) || put_uleb(b, m.ntypes + 2) || put_uleb(b, m.ntypes + 3);
	rc = rc || (hdr && put_uleb(b, m.ntypes + 2 + ntw));

	b = &sb[5];
	if ((s = m.byid[5])) {
		rc = rc || put_uleb(b, (uint64_t) m.ndef_mems + 1) ||
			 dm_buf_put(b, m.mbody, (size_t) (m.in + s->end - m.mbody));
	}
	else {
		created[5] = 1;
		rc = rc || put_uleb(b, 1);
	}
	rc = rc || put_u8(b, 1) || put_uleb(b, pages) || put_uleb(b, pages);

	// exported so a JavaScript host can read the counters at its boundaries (adapter profiles);
	// wasmtime coredumps hold every memory either way
	b = &sb[7];
	if ((s = m.byid[7])) {
		cur c = sec_cur(&m, s);
		uint32_t cnt;
		if (c_u32(&c, &cnt)) {
			rc = fail(err, DM_EINVAL, "bad export count");
			goto done;
		}
		rc = rc || put_uleb(b, (uint64_t) cnt + 1) || dm_buf_put(b, c.p, (size_t) (c.end - c.p));
	}
	else {
		created[7] = 1;
		rc = rc || put_uleb(b, 1);
	}
	rc = rc || put_uleb(b, 16) || dm_buf_put(b, "__folio_counters", 16) || put_u8(b, 2) ||
		 put_uleb(b, w.cmem);

	// the header is written by a start function, not a data segment: wasmparser refuses a module
	// with more than 100000 data segments, and a module can already sit at that count
	uint32_t old = 0, past = w.nsites > DM_INSTR_SITE_CAP ? w.nsites - DM_INSTR_SITE_CAP : 0;
	int has_old = 0;
	b = &sb[8];
	if (hdr && (s = m.byid[8])) {
		cur c = sec_cur(&m, s);
		if (c_u32(&c, &old) || c.p != c.end) {
			rc = fail(err, DM_EINVAL, "bad start section");
			goto done;
		}
		has_old = 1;
	}
	if (hdr) {
		created[8] = !m.byid[8];
		rc = rc || put_uleb(b, (uint64_t) w.helper + 2 + nws);
	}

	b = &sb[10];
	created[10] = !cs;
	rc = rc || put_uleb(b, (uint64_t) m.ndef_funcs + 2 + nws + hdr);
	if (w.code.n) rc = rc || dm_buf_put(b, w.code.p, w.code.n);
	rc = rc || put_helper(b, w.cmem) || put_sample(b, w.cmem);
	if (w.ws)
		rc = rc || put_wsa(b, w.cmem, w.helper + 4) || put_wsb(b, w.cmem, w.helper + 4) ||
			 put_ws(b, w.cmem, w.helper + 5, w.helper + 6) || put_setbit(b, w.cmem) ||
			 put_datum(b, w.cmem);
	rc = rc || (hdr && put_start(b, w.cmem, w.nsites, past, w.ws, has_old, old));
	if (rc) {
		rc = fail(err, DM_ENOMEM, "out of memory");
		goto done;
	}

	// output, sections in order; a created section goes before the first later-ranked one
	static const uint8_t order[] = {1, 3, 5, 7, 8, 10};
	int replaced[14] = {0};
	replaced[1] = replaced[3] = replaced[5] = replaced[7] = replaced[10] = 1;
	replaced[8] = hdr;
	rc = dm_buf_put(out, magic, 8);
	for (size_t i = 0; !rc && i < m.nsecs; i++) {
		const sec* x = &m.secs[i];
		if (x->id) {
			for (int k = 0; !rc && k < (int) sizeof order; k++)
				if (created[order[k]] && rank_of[order[k]] < rank_of[x->id]) {
					rc = put_section(out, order[k], &sb[order[k]]);
					created[order[k]] = 0;
				}
		}
		if (rc) break;
		if (x->id && replaced[x->id])
			rc = put_section(out, x->id, &sb[x->id]);
		else
			rc = dm_buf_put(out, in + x->hdr, x->end - x->hdr);
	}
	for (int k = 0; !rc && k < (int) sizeof order; k++)
		if (created[order[k]]) {
			rc = put_section(out, order[k], &sb[order[k]]);
			created[order[k]] = 0;
		}
	if (rc) {
		rc = fail(err, DM_ENOMEM, "out of memory");
		goto done;
	}

	info->counter_mem = w.cmem;
	info->counter_pages = pages;
	info->helper_func = w.helper;
	info->nsites = w.nsites;
	info->loads = w.loads;
	info->stores = w.stores;
	info->bulk = w.bulk;
	info->skipped = w.skipped;
	info->sites = w.sites;
	w.sites = NULL;
done:
	free_all(&m, &w, sb);
	return rc;
}

int dm_wasm_instrument_access(
	const uint8_t* in, size_t n, dm_buf* out, dm_instr_info* info, dm_error* err
) {
	return dm_wasm_instrument_access_opts(in, n, out, info, NULL, err);
}

void dm_instr_info_free(dm_instr_info* info) {
	free(info->sites);
	memset(info, 0, sizeof *info);
}

// #endregion
