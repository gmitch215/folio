#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"

// Recognizers return dead ranges and live block payloads only for blocks they validated, so a miss
// leaves bytes live. Confidence is validated bytes over the bytes from the first block to the end
// of memory; a zero tail counts as validated. Below 0.9 the result is "none".

#define MIN_CONF 0.9

// reads go straight to the sparse pages; flattening cost the declared size (up to 4 GiB) per call
typedef struct {
	const dm_mem* m;
	uint64_t n;
} flat;

typedef struct {
	uint64_t (*ranges)[2];
	size_t nranges, cap;
	uint64_t dead;
	uint64_t (*blocks)[2];
	size_t nblocks, bcap;
	uint64_t span_end, last_cur; // end of the last chunk walked, and where that chunk starts
	int last_inuse;
} ranges_t;

// #region memory

static const uint8_t* page_at(const flat* f, uint64_t p) {
	return p < f->m->npages ? dm_mem_page(f->m, (uint32_t) p) : NULL;
}

static uint32_t rd32(const flat* f, uint64_t off) {
	uint64_t o = off % DM_PAGE;
	if (o <= DM_PAGE - 4) {
		const uint8_t* pg = page_at(f, off / DM_PAGE);
		if (!pg) return 0;
		pg += o;
		return (uint32_t) pg[0] | (uint32_t) pg[1] << 8 | (uint32_t) pg[2] << 16 |
			   (uint32_t) pg[3] << 24;
	}
	uint32_t v = 0;
	for (int i = 0; i < 4; i++) {
		const uint8_t* pg = page_at(f, (off + i) / DM_PAGE);
		if (pg) v |= (uint32_t) pg[(off + i) % DM_PAGE] << (8 * i);
	}
	return v;
}

static int zero_from(const flat* f, uint64_t from) {
	for (uint64_t i = from; i < f->n;) {
		uint64_t p = i / DM_PAGE, end = (p + 1) * DM_PAGE;
		if (end > f->n) end = f->n;
		const uint8_t* pg = page_at(f, p);
		if (pg) {
			for (uint64_t j = i; j < end; j++) {
				if (pg[j % DM_PAGE]) return 0;
			}
		}
		i = end;
	}
	return 1;
}

// a header window [h, h+16) inside zero pages fails every scan (its size reads 0), so the scans
// jump to 16 bytes before the next populated page; that target keeps h's 4- and 8-byte alignment
static uint64_t skip_zero(const flat* f, uint64_t h) {
	uint64_t p = h / DM_PAGE, q = (h + 15) / DM_PAGE;
	if (page_at(f, p) || page_at(f, q)) return h;
	for (p = q + 1; p < f->m->npages; p++) {
		if (page_at(f, p)) return p * DM_PAGE - 16;
	}
	return f->n;
}

static int grow_pairs(uint64_t (**arr)[2], size_t* cap, size_t n) {
	if (n < *cap) return DM_OK;
	size_t nc = *cap ? *cap * 2 : 64;
	void* nr = realloc(*arr, nc * sizeof **arr);
	if (!nr) return DM_ENOMEM;
	*arr = nr;
	*cap = nc;
	return DM_OK;
}

static int push_range(ranges_t* r, uint64_t s, uint64_t e) {
	if (e <= s) return DM_OK;
	if (grow_pairs(&r->ranges, &r->cap, r->nranges)) return DM_ENOMEM;
	r->ranges[r->nranges][0] = s;
	r->ranges[r->nranges][1] = e;
	r->nranges++;
	r->dead += e - s;
	return DM_OK;
}

static int push_block(ranges_t* r, uint64_t s, uint64_t e) {
	if (e <= s) return DM_OK;
	if (grow_pairs(&r->blocks, &r->bcap, r->nblocks)) return DM_ENOMEM;
	r->blocks[r->nblocks][0] = s;
	r->blocks[r->nblocks][1] = e;
	r->nblocks++;
	return DM_OK;
}

// #endregion

// #region tinyimg-list

// header: prev, next, size, magic (free flag in bit 0). Blocks are contiguous: next == end of
// block.
static int tl_next(const flat* f, uint64_t h, uint32_t g, uint64_t* next) {
	if (h + 16 > f->n) return 0;
	uint32_t sz = rd32(f, h + 8);
	if (sz < 16) return 0;
	uint64_t end = h + 16 + (uint64_t) sz;
	if (end > f->n) return 0;
	uint32_t nx = rd32(f, h + 4);
	if (nx == 0) {
		*next = 0;
		return 1;
	}
	if (nx != end || nx + 16 > f->n) return 0;
	if ((rd32(f, nx + 12) & ~1u) != g || rd32(f, nx) != h) return 0;
	*next = nx;
	return 1;
}

// walks from head; emits dead ranges and live payloads when out is set, returns validated bytes
static uint64_t tl_walk(const flat* f, uint64_t head, uint32_t g, ranges_t* out) {
	uint64_t cur = head, valid = 0;
	for (;;) {
		if ((rd32(f, cur + 12) & ~1u) != g) break;
		uint64_t nx;
		if (!tl_next(f, cur, g, &nx)) break;
		uint64_t end = cur + 16 + (uint64_t) rd32(f, cur + 8);
		valid += end - cur;
		if (out) {
			int freeb = rd32(f, cur + 12) & 1;
			out->span_end = end;
			out->last_cur = cur;
			out->last_inuse = !freeb;
			if (freeb ? push_range(out, cur + 16, end) : push_block(out, cur + 16, end))
				return valid;
		}
		if (nx == 0) {
			if (zero_from(f, end)) valid += f->n - end;
			break;
		}
		cur = nx;
	}
	return valid;
}

// the magic group with the most contiguous links; chains start at a header with prev == 0
static int tl_pick_group(const flat* f, uint32_t* g_out) {
	uint32_t* gs = NULL;
	size_t *cs = NULL, ng = 0, cap = 0;
	int rc = DM_OK;
	for (uint64_t h = 0; h + 16 <= f->n; h += 4) {
		if ((h = skip_zero(f, h)) + 16 > f->n) break;
		uint32_t g = rd32(f, h + 12) & ~1u;
		uint64_t nx;
		if (!tl_next(f, h, g, &nx) || nx == 0) continue;
		size_t i;
		for (i = 0; i < ng && gs[i] != g; i++) {
		}
		if (i == ng) {
			if (ng == cap) {
				size_t nc = cap ? cap * 2 : 16;
				uint32_t* ngs = realloc(gs, nc * sizeof *gs);
				size_t* ncs = ngs ? realloc(cs, nc * sizeof *cs) : NULL;
				if (!ncs) {
					rc = DM_ENOMEM;
					break;
				}
				gs = ngs;
				cs = ncs;
				cap = nc;
			}
			gs[ng] = g;
			cs[ng] = 0;
			ng++;
		}
		cs[i]++;
	}
	int found = 0;
	size_t best = 0;
	for (size_t i = 0; rc == DM_OK && i < ng; i++) {
		if (!found || cs[i] > best || (cs[i] == best && gs[i] < *g_out)) {
			best = cs[i];
			*g_out = gs[i];
			found = 1;
		}
	}
	free(gs);
	free(cs);
	return rc ? rc : (found ? 1 : 0);
}

static int recognize_tinyimg(const flat* f, ranges_t* out, double* conf, uint64_t* start) {
	uint32_t g = 0;
	*conf = 0;
	int picked = tl_pick_group(f, &g);
	if (picked < 0) return picked;
	if (!picked) return DM_OK;
	uint64_t best_v = 0, best_head = 0;
	for (uint64_t h = 0; h + 16 <= f->n; h += 4) {
		if ((h = skip_zero(f, h)) + 16 > f->n) break;
		if ((rd32(f, h + 12) & ~1u) != g || rd32(f, h) != 0) continue;
		uint64_t v = tl_walk(f, h, g, NULL);
		if (v > best_v) {
			best_v = v;
			best_head = h;
		}
	}
	if (!best_v) return DM_OK;
	*conf = (double) best_v / (double) (f->n - best_head);
	if (*conf < MIN_CONF) return DM_OK;
	*start = best_head;
	return tl_walk(f, best_head, g, out) == best_v ? DM_OK : DM_EINVAL;
}

// #endregion

// #region dlmalloc

// chunk: prev_foot, head = size | PINUSE (bit 0) | CINUSE (bit 1); fd/bk at +8/+12 when free.
// Live payloads are the in-use chunks' bodies [c+8, end); dead ranges are the free chunks' bodies
// past fd/bk.
static int dl_emit(ranges_t* o, uint64_t cur, uint64_t next, int cinuse) {
	o->span_end = next;
	o->last_cur = cur;
	o->last_inuse = cinuse;
	return cinuse ? push_block(o, cur + 8, next) : push_range(o, cur + 16, next);
}

// the sentinel after a top chunk clears its prev bit and ends the memory or the untouched tail
static int top_sentinel(const flat* f, uint64_t y) {
	if (y + 16 > f->n) return 0;
	uint32_t sz = rd32(f, y + 4) & ~7u;
	if (sz < 16 || y + sz > f->n) return 0;
	uint64_t z = y + sz;
	return z == f->n || (z + 8 <= f->n && rd32(f, z + 4) == 0 && zero_from(f, z));
}

static uint64_t dl_walk(const flat* f, uint64_t c, ranges_t* out, int* nch) {
	uint64_t valid = 0, cur = c;
	int topped = 0;
	*nch = 0;
	for (;;) {
		uint32_t head = rd32(f, cur + 4);
		uint32_t size = head & ~7u;
		int cinuse = (head >> 1) & 1;
		if (size < 16 || cur + size > f->n) break;
		uint64_t next = cur + size;
		if (next < f->n) {
			if (next + 8 > f->n) break;
			if (rd32(f, next + 4) == 0 && zero_from(f, next)) {
				// the chunk ends where memory is still untouched
				valid += size + (f->n - next);
				(*nch)++;
				if (out && dl_emit(out, cur, next, cinuse)) return valid;
				break;
			}
			if ((int) (rd32(f, next + 4) & 1) != cinuse) break;
			if (!cinuse && rd32(f, next) != size) {
				if (topped || !top_sentinel(f, next)) break;
				topped = 1;
			}
		}
		valid += size;
		(*nch)++;
		if (out && dl_emit(out, cur, next, cinuse)) return valid;
		if (next == f->n) break;
		cur = next;
	}
	return valid;
}

// a start is accepted when its chain validates MIN_CONF of the memory from it to the end
static int dl_accept(const flat* f, uint64_t c, uint64_t* v, double* conf) {
	int nch = 0;
	*v = dl_walk(f, c, NULL, &nch);
	*conf = nch < 2 ? 0 : (double) *v / (double) (f->n - c);
	return nch >= 2 && *conf >= MIN_CONF;
}

// emscripten puts the heap above the stack, so the stack pointer's initial value is tried first;
// the scan from the end of the data segments keeps going past starts that fail MIN_CONF
static uint64_t dl_find_start(const flat* f, const dm_static* s, uint64_t* v, double* conf) {
	uint64_t sp = 0, start = 0;
	int have_sp = 0;
	*conf = 0;
	if (s) {
		const dm_seg* segs = NULL;
		size_t n = dm_static_segments(s, &segs);
		for (size_t i = 0; i < n; i++) {
			if (!segs[i].placed || segs[i].mem != 0) continue;
			uint64_t e = segs[i].offset + segs[i].len;
			if (e > start) start = e;
		}
		start = (start + 7) & ~(uint64_t) 7;
		have_sp = dm_static_stack_pointer(s, &sp);
	}
	double c_conf;
	if (have_sp) {
		uint64_t c = (sp + 7) & ~(uint64_t) 7;
		if (c + 16 <= f->n) {
			if (dl_accept(f, c, v, &c_conf)) {
				*conf = c_conf;
				return c;
			}
			*conf = c_conf;
		}
	}
	for (uint64_t c = start; c + 16 <= f->n; c += 8) {
		if ((c = skip_zero(f, c)) + 16 > f->n) break;
		if (dl_accept(f, c, v, &c_conf)) {
			*conf = c_conf;
			return c;
		}
		if (c_conf > *conf) *conf = c_conf;
	}
	return UINT64_MAX;
}

// #endregion

static int refuse(dm_error* err, const char* msg) {
	if (err) {
		err->code = DM_EREFUSE;
		snprintf(err->msg, sizeof err->msg, "%s", msg);
	}
	return DM_EREFUSE;
}

// authoritative mode: heap_base must start a valid chain, and the chain must agree with every other
// key
static int recognize_manifest(
	const flat* f, const dm_alloc_hint* h, ranges_t* r, double* conf, dm_error* err
) {
	uint64_t c = h->heap_base, v = 0;
	if (c + 16 > f->n || !dl_accept(f, c, &v, conf))
		return refuse(err, "alloc: manifest heap_base does not start a valid chain");
	int walked = 0;
	if (dl_walk(f, c, r, &walked) != v)
		return refuse(err, "alloc: manifest chain failed to re-walk");
	if (h->has_stack && c >= h->stack_lo && c < h->stack_hi)
		return refuse(err, "alloc: manifest heap_base lies in the stack");
	if (h->has_brk && r->span_end != h->brk)
		return refuse(err, "alloc: manifest brk is not where the chain ends");
	// emscripten's dlmalloc keeps its state in a static global (_gm_), below the stack and heap;
	// the ledger85 manifests put it at 4,292,160 against heap_base 12,805,488
	if (h->has_mstate) {
		int in_chain = h->mstate >= c && h->mstate < r->span_end;
		int in_static =
			h->mstate < c && !(h->has_stack && h->mstate >= h->stack_lo && h->mstate < h->stack_hi);
		if (!in_chain && !in_static)
			return refuse(
				err, "alloc: manifest mstate lies neither in the chain nor in static memory"
			);
	}
	if (h->has_align && h->malloc_alignment) {
		for (size_t i = 0; i < r->nblocks; i++) {
			if (r->blocks[i][0] % h->malloc_alignment)
				return refuse(err, "alloc: manifest malloc_alignment does not match the payloads");
		}
	}
	return DM_OK;
}

// the address census: where the live bytes sit and what the chain leaves after the last of them
static void census(dm_alloc_map* a, const ranges_t* r, uint64_t start) {
	uint64_t live = 0;
	for (size_t i = 0; i < r->nblocks; i++) live += r->blocks[i][1] - r->blocks[i][0];
	uint64_t a_max = r->nblocks ? r->blocks[r->nblocks - 1][1] : 0;
	a->heap_base_used = start;
	a->live_bytes = live;
	a->meta_bytes = r->span_end - start - live - r->dead;
	a->a_max = a_max;
	a->trailing_free = r->span_end - (a_max ? a_max : start);
	a->top_bytes = r->last_inuse ? 0 : r->span_end - r->last_cur;
}

// returns 1 with the chain in r, 0 when nothing validates, or an error code
static int dl_infer(const flat* f, const dm_static* s, ranges_t* r, uint64_t* start, double* conf) {
	uint64_t v = 0;
	uint64_t c = dl_find_start(f, s, &v, conf);
	if (c == UINT64_MAX) return 0;
	int walked = 0;
	if (dl_walk(f, c, r, &walked) != v) return DM_EINVAL;
	*start = c;
	return 1;
}

int dm_alloc_recognize(const dm_mem* m, const dm_static* s, dm_alloc_map* out, dm_error* err) {
	return dm_alloc_recognize_hint(m, s, NULL, out, err);
}

int dm_alloc_recognize_hint(
	const dm_mem* m, const dm_static* s, const dm_alloc_hint* hint, dm_alloc_map* out, dm_error* err
) {
	if (!m || !out) return DM_EINVAL;
	memset(out, 0, sizeof *out);
	strcpy(out->family, "none");
	flat f = {m, m->size};
	int rc = DM_OK;
	ranges_t r;
	memset(&r, 0, sizeof r);
	double conf = 0, conf_t = 0, conf_d = 0;
	uint64_t start = 0;
	const char *family = NULL, *mode = "inferred";
	if (hint && hint->has_heap_base) {
		rc = recognize_manifest(&f, hint, &r, &conf, err);
		if (!rc) {
			family = "dlmalloc";
			mode = "authoritative";
			start = hint->heap_base;
		}
	}
	else {
		rc = recognize_tinyimg(&f, &r, &conf_t, &start);
		if (!rc && conf_t >= MIN_CONF) {
			family = "tinyimg-list";
			conf = conf_t;
		}
		else {
			free(r.ranges);
			free(r.blocks);
			memset(&r, 0, sizeof r);
			if (!rc) {
				int found = dl_infer(&f, s, &r, &start, &conf_d);
				if (found < 0)
					rc = found;
				else if (found) {
					family = "dlmalloc";
					conf = conf_d;
				}
			}
		}
	}
	if (rc) {
		free(r.ranges);
		free(r.blocks);
		if (err && !err->msg[0]) {
			err->code = rc;
			strcpy(err->msg, "alloc: recognized chain failed to re-walk");
		}
		return rc;
	}
	if (!family) {
		free(r.ranges);
		free(r.blocks);
		out->confidence = conf_t > conf_d ? conf_t : conf_d;
		return DM_OK;
	}
	strcpy(out->family, family);
	strcpy(out->mode, mode);
	out->confidence = conf;
	out->dead_bytes = r.dead;
	out->nranges = r.nranges;
	out->ranges = r.ranges;
	out->nblocks = r.nblocks;
	out->blocks = r.blocks;
	census(out, &r, start);
	return DM_OK;
}

void dm_alloc_map_free(dm_alloc_map* a) {
	if (!a) return;
	free(a->ranges);
	free(a->blocks);
	a->ranges = NULL;
	a->blocks = NULL;
	a->nranges = 0;
	a->nblocks = 0;
}
