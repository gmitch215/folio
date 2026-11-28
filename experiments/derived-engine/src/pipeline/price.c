#define _POSIX_C_SOURCE 199309L

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "engine.h"
#include "zstd.h"

#if defined(__AVX2__)
	#include <immintrin.h>
#endif

#define NA (DM_PAGE + 4)
#define NO_MATCH INT32_MIN
#define WINDOW 65536u
#define TIME_RUNS 5

// test seam: the v5 parity run sets 4; the engine default is 8
static int c_max = 8;

void dm_price_internal_set_c_max(int c) {
	c_max = c < 1 ? 1 : c > 8 ? 8 : c;
}

// measurement seam: v5's per-block geometry (live blocks as [start, length incl. header]); NULL =
// gaps
static const uint64_t (*seam_cur)[2];
static size_t seam_ncur;
static const uint64_t (*seam_par)[2];
static size_t seam_npar;
static int seam_real_view;

void dm_price_internal_set_real_view(int on) {
	seam_real_view = on;
}

void dm_codec_internal_set_block_start(int64_t lo);
void dm_codec_internal_cost_all(
	const uint8_t* page, const dm_codec_ctx* base, const dm_codec_ctx* lut,
	const dm_codec_ctx* match, uint16_t cost[DM_NPRED]
);
int dm_codec_internal_reference_cost(int pred, const uint8_t* page, const dm_codec_ctx* c);

// measurement seam: price every page twice and count disagreements with the per-byte reference
static int check_ref;
static uint64_t ref_mismatch;

void dm_price_internal_set_check_reference(int on) {
	check_ref = on;
	ref_mismatch = 0;
}

uint64_t dm_price_internal_reference_mismatches(void) {
	return ref_mismatch;
}

// verify rate: 0 never, 1 every page, N a deterministic 1 in N by hash of (bin, snap, page)
static int verify_page(const dm_price_cfg* cfg, uint32_t page) {
	if (cfg->verify <= 0) return 0;
	if (cfg->verify == 1) return 1;
	uint64_t x = cfg->bin_id * 0x9E3779B97F4A7C15ull + ((uint64_t) cfg->snap_id << 32 | page);
	x ^= x >> 33;
	x *= 0xFF51AFD7ED558CCDull;
	x ^= x >> 33;
	x *= 0xC4CEB9FE1A85EC53ull;
	x ^= x >> 33;
	return x % (uint64_t) cfg->verify == 0;
}

void dm_price_internal_set_v5_geometry(
	const uint64_t (*cur)[2], size_t ncur, const uint64_t (*par)[2], size_t npar
) {
	seam_cur = cur;
	seam_ncur = ncur;
	seam_par = par;
	seam_npar = npar;
}

// #region buffers

typedef struct {
	uint64_t gs, gl; // block: gap between dead ranges (header included)
	uint64_t ps, pl; // payload used for discovery and LUT fitting
	int has_d, C, S;
	int C_model;
	uint8_t* T;
} region;

typedef struct {
	uint8_t *cur, *view, *live, *par, *mod;
	uint64_t size, psize, msize;
	int npages;
} snap;

static void materialize(const dm_mem* m, uint8_t* dst, uint64_t bytes) {
	memset(dst, 0, bytes);
	if (!m) return;
	for (uint32_t p = 0; p < m->npages; p++) {
		const uint8_t* pg = dm_mem_page(m, p);
		uint64_t off = (uint64_t) p * DM_PAGE;
		if (pg && off < bytes)
			memcpy(dst + off, pg, off + DM_PAGE <= bytes ? DM_PAGE : bytes - off);
	}
}

// #endregion

// #region discovery

typedef struct {
	int C, S;
} disc;

static uint32_t lcg(uint32_t* seed) {
	*seed = *seed * 1103515245u + 12345u;
	return *seed;
}

// v5 discover: channel count and row stride by minimizing sampled mean |b[i] - b[i-L]|
static disc discover(const uint8_t* b, uint64_t start, uint64_t len, int cmax) {
	disc d = {1, 0};
	uint32_t seed = (uint32_t) start;
	uint64_t span = len > 140000 ? len - 140000 : 1;
	uint64_t sam[384];
	int ns = 0;
	for (int t = 0; t < 384; t++) {
		uint64_t i = start + 70000 + lcg(&seed) % span;
		if (i < start + len) sam[ns++] = i;
	}
	double bc = INFINITY;
	for (int C = 1; C <= cmax; C++) {
		double s = 0;
		for (int q = 0; q < ns; q++) s += (double) abs((int) b[sam[q]] - (int) b[sam[q] - C]);
		double v = s / ns;
		if (v < bc) {
			bc = v;
			d.C = C;
		}
	}
	double bs = INFINITY;
	for (uint64_t w = 16; w <= 8192; w++) {
		uint64_t L = w * (uint64_t) d.C;
		if (L > 65536) break;
		double s = 0;
		for (int q = 0; q < ns; q++) s += (double) abs((int) b[sam[q]] - (int) b[sam[q] - L]);
		double v = s / ns;
		if (v < bs) {
			bs = v;
			d.S = (int) L;
		}
	}
	return d;
}

// per-phase transfer function from parent byte to current byte, majority per (phase, parent byte);
// ties go to the value seen first in the region
static uint8_t* lut_fit(
	const uint8_t* cur, const uint8_t* par, const uint8_t* live, uint64_t start, uint64_t len, int C
) {
	typedef struct {
		uint32_t cnt, first;
	} slot;
	size_t nk = (size_t) C * 256;
	slot* tab = calloc(nk * 256, sizeof *tab);
	uint32_t *bn = calloc(nk, sizeof *bn), *bf = calloc(nk, sizeof *bf);
	uint8_t* T = calloc(nk, 1);
	if (!tab || !bn || !bf || !T) {
		free(tab);
		free(bn);
		free(bf);
		free(T);
		return NULL;
	}
	// one pass per phase; equal (parent, current) pairs in a row are counted in one step
	uint32_t seq = 1;
	uint64_t end = start + len;
	for (int q = 0; q < C; q++) {
		uint64_t i = start + (uint64_t) ((q + C - (int) (start % (uint64_t) C)) % C);
		uint32_t run = 0, prev = 0;
		for (;; i += (uint64_t) C) {
			uint32_t v = 0;
			int more = i < end;
			if (more) {
				if (!live[i]) continue;
				v = (uint32_t) par[i] << 8 | cur[i];
				if (run && v == prev) {
					run++;
					continue;
				}
			}
			if (run) {
				size_t key = (size_t) q * 256 + (prev >> 8);
				slot* s = &tab[key * 256 + (prev & 255)];
				uint32_t was = s->cnt;
				s->cnt += run;
				if (!was) s->first = seq++;
				if (s->cnt > bn[key] || (s->cnt == bn[key] && s->first < bf[key])) {
					bn[key] = s->cnt;
					bf[key] = s->first;
					T[key] = (uint8_t) (prev & 255);
				}
			}
			if (!more) break;
			prev = v;
			run = 1;
		}
	}
	free(tab);
	free(bn);
	free(bf);
	return T;
}

// #endregion

// #region anchors

typedef struct {
	uint32_t *key, *pos;
	size_t cap;
} anchor_idx;

static uint32_t hash12(const uint8_t* b, uint64_t i) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	uint32_t a, c, d;
	memcpy(&a, b + i, 4);
	memcpy(&c, b + i + 4, 4);
	memcpy(&d, b + i + 8, 4);
#else
	uint32_t a = (uint32_t) b[i] | (uint32_t) b[i + 1] << 8 | (uint32_t) b[i + 2] << 16 |
				 (uint32_t) b[i + 3] << 24;
	uint32_t c = (uint32_t) b[i + 4] | (uint32_t) b[i + 5] << 8 | (uint32_t) b[i + 6] << 16 |
				 (uint32_t) b[i + 7] << 24;
	uint32_t d = (uint32_t) b[i + 8] | (uint32_t) b[i + 9] << 8 | (uint32_t) b[i + 10] << 16 |
				 (uint32_t) b[i + 11] << 24;
#endif
	return a ^ (c * 0x9E3779B1u) ^ (d * 0x85ebca6bu);
}

static size_t anchor_slot(const anchor_idx* ix, uint32_t k) {
	size_t s = (k * 0x9E3779B1u) & (ix->cap - 1);
	while (ix->pos[s] != UINT32_MAX && ix->key[s] != k) s = (s + 1) & (ix->cap - 1);
	return s;
}

static void anchor_put(anchor_idx* ix, const uint8_t* par, uint64_t i) {
	uint32_t k = hash12(par, i);
	size_t s = anchor_slot(ix, k);
	ix->key[s] = k;
	ix->pos[s] = (uint32_t) i;
}

// parent_live with blocks: v5 rule, anchors on 64-byte steps from each live block of 8192 bytes or
// more
static int anchor_build(anchor_idx* ix, const uint8_t* par, uint64_t size, const dm_alloc_map* pl) {
	size_t n = size / 64 + 1, cap = 1;
	while (cap < 2 * n) cap <<= 1;
	ix->cap = cap;
	ix->key = malloc(cap * sizeof *ix->key);
	ix->pos = malloc(cap * sizeof *ix->pos);
	if (!ix->key || !ix->pos) return DM_ENOMEM;
	memset(ix->pos, 0xFF, cap * sizeof *ix->pos);
	if (seam_par) {
		for (size_t b = 0; b < seam_npar; b++) {
			uint64_t s = seam_par[b][0], l = seam_par[b][1];
			if (l < 8192) continue;
			for (uint64_t i = s + 16; i + 16 < s + l; i += 64) anchor_put(ix, par, i);
		}
		return DM_OK;
	}
	if (pl && pl->nblocks) {
		for (size_t b = 0; b < pl->nblocks; b++) {
			uint64_t ps = pl->blocks[b][0], pe = pl->blocks[b][1];
			if (pe < ps || pe - ps + 16 < 8192) continue;
			for (uint64_t i = ps; i + 16 < pe; i += 64) anchor_put(ix, par, i);
		}
		return DM_OK;
	}
	for (uint64_t i = 0; i + 16 <= size; i += 64) anchor_put(ix, par, i);
	return DM_OK;
}

static void anchor_free(anchor_idx* ix) {
	free(ix->key);
	free(ix->pos);
}

// #endregion

// #region page statistics

typedef struct {
	int liven, changed, zero;
} pstat;

// live bytes, live bytes differing from the parent page, and whether the page is all zero
static void page_stats(const uint8_t* cur, const uint8_t* live, const uint8_t* par, pstat* r) {
	int liven = 0, changed = 0;
	uint8_t any = 0;
#if defined(__AVX2__)
	const __m256i zero = _mm256_setzero_si256();
	__m256i acc = zero;
	for (int b = 0; b < DM_PAGE; b += 32) {
		__m256i x = _mm256_loadu_si256((const __m256i*) (cur + b));
		__m256i l = _mm256_loadu_si256((const __m256i*) (live + b));
		uint32_t lm = ~(uint32_t) _mm256_movemask_epi8(_mm256_cmpeq_epi8(l, zero));
		liven += __builtin_popcount(lm);
		acc = _mm256_or_si256(acc, x);
		if (par) {
			__m256i y = _mm256_loadu_si256((const __m256i*) (par + b));
			uint32_t ne = ~(uint32_t) _mm256_movemask_epi8(_mm256_cmpeq_epi8(x, y));
			changed += __builtin_popcount(ne & lm);
		}
	}
	any = !_mm256_testz_si256(acc, acc);
#else
	for (int i = 0; i < DM_PAGE; i++) {
		liven += live[i] != 0;
		any |= cur[i];
		if (par) changed += live[i] && cur[i] != par[i];
	}
#endif
	r->liven = liven;
	r->changed = changed;
	r->zero = !any;
}

// byte histogram of the live bytes (live holds 0 or 1)
static void live_hist(const uint8_t* cur, const uint8_t* live, uint32_t* h) {
	uint32_t t[4][256];
	memset(t, 0, sizeof t);
	for (int i = 0; i < DM_PAGE; i += 4) {
		t[0][cur[i]] += live[i];
		t[1][cur[i + 1]] += live[i + 1];
		t[2][cur[i + 2]] += live[i + 2];
		t[3][cur[i + 3]] += live[i + 3];
	}
	for (int v = 0; v < 256; v++) h[v] = t[0][v] + t[1][v] + t[2][v] + t[3][v];
}

// #endregion

// #region features

static double log2_plus1(double x) {
	return log2(x + 1.0);
}

static void page_features(
	const snap* s, uint64_t a0, int p, const region* m, const uint8_t* par, const uint8_t* mod,
	const uint8_t* T, float* feat
) {
	const uint8_t *cur = s->cur + a0, *live = s->live + a0;
	int Cs = m && m->has_d ? m->C : 3;
	int S = m && m->has_d ? m->S : 0;
	int Cm = m ? m->C_model : 1;
	int n = 0, z = 0, eqm = 0, eqb = 0, lut = 0;
	double d1 = 0, dC = 0, dS = 0, dt = 0;
	int seen[256] = {0}, nseen = 0;
	int nw = 0;
	for (uint32_t t = 0; t < 256; t++) {
		uint64_t off = ((uint64_t) ((uint32_t) (t * 2654435761ull) >> 20)) % DM_PAGE;
		if (!live[off]) continue;
		n++;
		uint8_t v = cur[off];
		if (!v) z++;
		if (!seen[v]) {
			seen[v] = 1;
			nseen++;
		}
		uint64_t addr = a0 + off;
		if (mod) eqm += v == mod[off];
		if (par) eqb += v == par[off];
		if (off > 0) d1 += abs((int) v - (int) cur[off - 1]);
		if ((int64_t) off - Cs >= 0) dC += abs((int) v - (int) cur[off - Cs]);
		if (S && (int64_t) addr - S >= 0) {
			int64_t j = (int64_t) addr - S;
			dS += abs((int) v - (int) s->cur[j]);
		}
		if (par) {
			dt += abs((int) (int8_t) (uint8_t) (v - par[off]));
			if (T && v == T[(addr % (uint64_t) Cm) * 256 + par[off]]) lut++;
		}
		uint64_t w0 = addr & ~3ull;
		if (w0 + 4 <= s->size) {
			uint32_t word = (uint32_t) s->cur[w0] | (uint32_t) s->cur[w0 + 1] << 8 |
							(uint32_t) s->cur[w0 + 2] << 16 | (uint32_t) s->cur[w0 + 3] << 24;
			uint32_t prev = 0;
			if (w0 >= a0 + 4) {
				uint64_t q = w0 - 4;
				prev = (uint32_t) s->cur[q] | (uint32_t) s->cur[q + 1] << 8 |
					   (uint32_t) s->cur[q + 2] << 16 | (uint32_t) s->cur[q + 3] << 24;
			}
			int32_t dd = (int32_t) (word - prev);
			nw += (dd < 256 && dd > -256);
		}
	}
	double nn = n ? n : 1;
	feat[0] = (float) (z / nn);
	feat[1] = (float) (nseen / 256.0);
	feat[2] = (float) (eqm / nn);
	feat[3] = (float) (eqb / nn);
	feat[4] = (float) (d1 / nn);
	feat[5] = (float) (dC / nn);
	feat[6] = S ? (float) (dS / nn) : 255.0f;
	feat[7] = (float) (dt / nn);
	feat[8] = (float) (lut / nn);
	feat[9] = (float) log2_plus1((double) (m ? m->gl : 4096));
	feat[10] = p % 8 == 0 ? 1.0f : 0.0f;
	feat[11] = (float) (nw / nn);
}

// #endregion

// #region timing

static int cmp_double(const void* a, const void* b) {
	double x = *(const double*) a, y = *(const double*) b;
	return x < y ? -1 : x > y;
}

static double now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double) ts.tv_sec * 1e9 + (double) ts.tv_nsec;
}

// #endregion

// #region snapshot

typedef struct {
	dm_codec_ctx base, lut, match;
} ctxs;

static int ctx_for(int pred, const ctxs* x, const dm_codec_ctx** out) {
	if (pred == DM_P_LUT)
		*out = &x->lut;
	else if (pred == DM_P_MATCH)
		*out = &x->match;
	else
		*out = &x->base;
	return DM_OK;
}

static int build_regions(
	const dm_alloc_map* live, uint64_t size, const uint8_t* cur, const uint8_t* livemask,
	const uint8_t* par, uint64_t psize, region** out, size_t* nout
) {
	size_t cap = 64, n = 0;
	region* r = malloc(cap * sizeof *r);
	if (!r) return DM_ENOMEM;
	int windows = !live || strcmp(live->family, "none") == 0;
	if (seam_cur) {
		for (size_t b = 0; b < seam_ncur; b++) {
			if (n == cap) {
				cap *= 2;
				r = realloc(r, cap * sizeof *r);
				if (!r) return DM_ENOMEM;
			}
			region x = {0};
			x.gs = seam_cur[b][0];
			x.gl = seam_cur[b][1];
			if (x.gl > 16) {
				x.ps = x.gs + 16;
				x.pl = x.gl - 16;
			}
			r[n++] = x;
		}
	}
	else if (live && live->nblocks) {
		for (size_t b = 0; b < live->nblocks; b++) {
			if (n == cap) {
				cap *= 2;
				r = realloc(r, cap * sizeof *r);
				if (!r) return DM_ENOMEM;
			}
			uint64_t ps = live->blocks[b][0], pe = live->blocks[b][1];
			region x = {0};
			x.gs = ps >= 16 ? ps - 16 : 0;
			x.gl = pe - x.gs;
			x.ps = ps;
			x.pl = pe > ps ? pe - ps : 0;
			r[n++] = x;
		}
	}
	else if (windows) {
		for (uint64_t g = 0; g < size; g += WINDOW) {
			if (n == cap) {
				cap *= 2;
				r = realloc(r, cap * sizeof *r);
				if (!r) return DM_ENOMEM;
			}
			region x = {0};
			x.gs = g;
			x.gl = size - g < WINDOW ? size - g : WINDOW;
			x.ps = x.gs;
			x.pl = x.gl;
			r[n++] = x;
		}
	}
	else {
		uint64_t pos = 0;
		for (size_t k = 0; k <= live->nranges; k++) {
			uint64_t end = k < live->nranges ? live->ranges[k][0] : size;
			if (end > size) end = size;
			if (end > pos) {
				if (n == cap) {
					cap *= 2;
					r = realloc(r, cap * sizeof *r);
					if (!r) return DM_ENOMEM;
				}
				region x = {0};
				x.gs = pos;
				x.gl = end - pos;
				if (x.gl > 16) {
					x.ps = pos + 16;
					x.pl = x.gl - 16;
				}
				r[n++] = x;
			}
			if (k < live->nranges) pos = live->ranges[k][1] > pos ? live->ranges[k][1] : pos;
		}
	}
	for (size_t k = 0; k < n; k++) {
		region* x = &r[k];
		x->has_d = x->pl >= 65536;
		x->C = 1;
		x->S = 0;
		if (x->has_d) {
			disc d = discover(cur, x->ps, x->pl, c_max);
			x->C = d.C;
			x->S = d.S;
		}
		x->C_model = x->has_d ? x->C : 1;
		x->T = NULL;
		if (x->gl >= 16384 && x->gs + x->gl <= psize && par && x->pl) {
			x->T = lut_fit(cur, par, livemask, x->ps, x->pl, x->C_model);
			if (!x->T) {
				for (size_t q = 0; q <= k; q++) free(r[q].T);
				free(r);
				return DM_ENOMEM;
			}
		}
	}
	*out = r;
	*nout = n;
	return DM_OK;
}

int dm_price_snapshot(
	const dm_price_cfg* cfg, const dm_mem* cur, const dm_mem* parent, const dm_mem* module_img,
	const dm_alloc_map* live, dm_row_sink* rows, dm_sample_sink* samples, dm_price_stats* st,
	dm_error* err
) {
	if (!cfg || !cur || !st) return DM_EINVAL;
	memset(st, 0, sizeof *st);
	snap s = {0};
	s.size = (uint64_t) cur->npages * DM_PAGE;
	s.npages = cur->npages;
	s.psize = parent ? (uint64_t) parent->npages * DM_PAGE : 0;
	s.msize = module_img ? (uint64_t) module_img->npages * DM_PAGE : 0;
	size_t total = (size_t) s.size;
	s.cur = malloc(total ? total : 1);
	s.view = malloc(total ? total : 1);
	s.live = malloc(total ? total : 1);
	s.par = malloc(s.psize ? s.psize : 1);
	s.mod = malloc(s.msize ? s.msize : 1);
	if (!s.cur || !s.view || !s.live || !s.par || !s.mod) {
		free(s.cur);
		free(s.view);
		free(s.live);
		free(s.par);
		free(s.mod);
		if (err) {
			err->code = DM_ENOMEM;
			strcpy(err->msg, "price: out of memory");
		}
		return DM_ENOMEM;
	}
	materialize(cur, s.cur, total);
	materialize(parent, s.par, s.psize);
	materialize(module_img, s.mod, s.msize);
	memset(s.live, 1, total);
	if (live && strcmp(live->family, "none") != 0) {
		for (size_t k = 0; k < live->nranges; k++) {
			uint64_t a = live->ranges[k][0], b = live->ranges[k][1];
			if (b > s.size) b = s.size;
			if (a < b) memset(s.live + a, 0, b - a);
		}
	}
	if (seam_real_view)
		memcpy(s.view, s.cur, total);
	else
		for (uint64_t i = 0; i < s.size; i++)
			s.view[i] = (uint8_t) (s.cur[i] & (uint8_t) (0 - s.live[i]));

	double* tns[DM_NPRED] = {0};
	size_t ntns[DM_NPRED] = {0}, capt[DM_NPRED] = {0};
	dm_buf enc = {0};
	uint8_t* decbuf = malloc(DM_PAGE);
	uint8_t* zstd_dst = malloc(ZSTD_compressBound(DM_PAGE));
	ZSTD_CCtx* zc = ZSTD_createCCtx();
	region* regs = NULL;
	size_t nreg = 0;
	int rc = build_regions(live, s.size, s.cur, s.live, s.par, s.psize, &regs, &nreg);
	int* blk = malloc(sizeof(int) * (size_t) (s.npages ? s.npages : 1));
	anchor_idx ix = {0};
	dm_mem vm = {0};
	if (rc || !blk) {
		rc = rc ? rc : DM_ENOMEM;
		goto out_fail;
	}
	for (int p = 0; p < s.npages; p++) blk[p] = -1;
	for (size_t k = 0; k < nreg; k++) {
		if (!regs[k].gl) continue;
		uint64_t p0 = regs[k].gs / DM_PAGE, p1 = (regs[k].gs + regs[k].gl - 1) / DM_PAGE;
		for (uint64_t p = p0; p <= p1 && p < (uint64_t) s.npages; p++) {
			if (blk[p] < 0 || regs[k].gl > regs[blk[p]].gl) blk[p] = (int) k;
		}
	}
	if (s.psize) {
		rc = anchor_build(&ix, s.par, s.psize, cfg->parent_live);
		if (rc) goto out_fail;
	}

	// earlier pages for the causal reads: the views, or the real bytes under the real-view seam
	uint8_t* cur_src = seam_real_view ? s.cur : s.view;
	vm.size = s.size;
	vm.npages = (uint32_t) s.npages;
	vm.pages = malloc(sizeof *vm.pages * (size_t) (s.npages ? s.npages : 1));
	if (!vm.pages) {
		rc = DM_ENOMEM;
		goto out_fail;
	}
	for (int p = 0; p < s.npages; p++) vm.pages[p] = cur_src + (uint64_t) p * DM_PAGE;

	dm_codec_ctx cbase_tmpl = {0};
	cbase_tmpl.parent_mem = parent;
	cbase_tmpl.cur_mem = &vm;
	int use_time = cfg->time_decode_every > 0;
	if (!decbuf || !zstd_dst || !zc) {
		rc = DM_ENOMEM;
		goto out_fail;
	}
	size_t zero_zsz = 0;
	{
		uint8_t* zp = calloc(1, DM_PAGE);
		if (!zp) {
			rc = DM_ENOMEM;
			goto out_fail;
		}
		zero_zsz = ZSTD_compressCCtx(zc, zstd_dst, ZSTD_compressBound(DM_PAGE), zp, DM_PAGE, 1);
		free(zp);
	}
	int verify_fail_first = -1;
	int verify_fails = 0;

	for (int p = 0; p < s.npages; p++) {
		uint64_t a0 = (uint64_t) p * DM_PAGE;
		const uint8_t *cur_p = s.cur + a0, *live_p = s.live + a0;
		const uint8_t* par_p = (s.psize && a0 + DM_PAGE <= s.psize) ? s.par + a0 : NULL;
		pstat ps;
		page_stats(cur_p, live_p, par_p, &ps);
		int liven = ps.liven;
		const region* m = blk[p] >= 0 ? &regs[blk[p]] : NULL;
		dm_codec_internal_set_block_start(m ? (int64_t) m->ps : 0);
		const uint8_t* mod_p = (s.msize && a0 + DM_PAGE <= s.msize) ? s.mod + a0 : NULL;
		const uint8_t* left = (p % 8 == 0 || p == 0) ? NULL : s.view + a0 - DM_PAGE;

		int32_t bd = NO_MATCH;
		if (liven && ix.pos) {
			uint32_t dv[256];
			int dc[256] = {0};
			int nd = 0;
			int16_t slot_idx[512];
			memset(slot_idx, 0xFF, sizeof slot_idx);
			for (int i = 0; i + 16 <= DM_PAGE; i += 16) {
				uint32_t k = hash12(cur_p, i);
				size_t slot = anchor_slot(&ix, k);
				if (ix.pos[slot] == UINT32_MAX) continue;
				int64_t d = (int64_t) ix.pos[slot] - (int64_t) (a0 + (uint64_t) i);
				uint32_t du = (uint32_t) (int32_t) d;
				uint32_t h = (du * 0x9E3779B1u) >> 23;
				int j;
				while ((j = slot_idx[h]) >= 0 && dv[j] != du) h = (h + 1) & 511;
				if (j < 0) {
					j = nd++;
					dv[j] = du;
					slot_idx[h] = (int16_t) j;
				}
				dc[j]++;
			}
			int bn = 0;
			for (int j = 0; j < nd; j++) {
				if (dc[j] > bn) {
					bn = dc[j];
					bd = (int32_t) dv[j];
				}
			}
		}

		dm_codec_ctx base = cbase_tmpl;
		base.left = left;
		base.parent = par_p;
		base.module = mod_p;
		base.live = live_p;
		base.lag_c = (uint16_t) (m ? (m->has_d ? m->C : 3) : 3);
		base.lag_s = (uint16_t) (m && m->has_d ? m->S : 0);
		base.page = (uint32_t) p;
		base.parent_mem = parent;
		base.match_off = NO_MATCH;
		ctxs cx;
		cx.base = base;
		cx.lut = base;
		cx.lut.lag_c = (uint16_t) (m ? m->C_model : 1);
		cx.lut.lut = m ? m->T : NULL;
		cx.match = base;
		cx.match.match_off = bd;

		dm_row row;
		memset(&row, 0, sizeof row);
		row.bin_id = cfg->bin_id;
		row.snap_id = cfg->snap_id;
		row.page = (uint32_t) p;
		row.family = cfg->family;
		row.live = (uint16_t) liven;
		row.split = cfg->split;

		uint16_t cost[DM_NPRED];
		for (int k = 0; k < DM_NPRED; k++) cost[k] = NA;
		if (liven == 0) {
			cost[DM_P_ZERO] = 4;
		}
		else {
			dm_codec_internal_cost_all(cur_p, &cx.base, &cx.lut, &cx.match, cost);
			if (check_ref) {
				for (int k = 0; k < DM_NPRED; k++) {
					if (k == DM_P_RAW) continue;
					const dm_codec_ctx* c;
					ctx_for(k, &cx, &c);
					int v = dm_codec_internal_reference_cost(k, cur_p, c);
					if (cost[k] != (uint16_t) (v > NA ? NA : v)) ref_mismatch++;
				}
			}
			if (cx.lut.lut && cost[DM_P_LUT] < NA) {
				size_t share = (size_t) (cx.lut.lag_c * 256);
				uint64_t pages_in = (m ? (m->gl + DM_PAGE - 1) / DM_PAGE : 1);
				if (pages_in < 1) pages_in = 1;
				share = (share + pages_in - 1) / pages_in;
				size_t total_c = cost[DM_P_LUT] + share;
				cost[DM_P_LUT] = (uint16_t) (total_c > NA ? NA : total_c);
			}
			cost[DM_P_RAW] = NA;
		}
		int best = DM_P_RAW;
		{
			uint32_t bc = cost[DM_P_RAW];
			for (int k = 0; k < DM_NPRED; k++) {
				if (cost[k] < bc) {
					bc = cost[k];
					best = k;
				}
			}
		}
		memcpy(row.cost, cost, sizeof cost);
		row.best = (uint8_t) best;

		uint8_t zero_page = (uint8_t) ps.zero;
		uint32_t hist[256];
		live_hist(cur_p, live_p, hist);
		double H = 0;
		for (int v = 0; v < 256; v++) {
			if (!hist[v] || !liven) continue;
			double q = (double) hist[v] / liven;
			H -= q * log2(q);
		}
		row.h0_milli = (uint16_t) lround(H * 1000.0);

		// the zstd baseline codes every byte; on a fully live page that is the zstd1 tier's input
		size_t zsz =
			zero_page ? zero_zsz
			: liven == DM_PAGE
				? (size_t) cost[DM_P_ZSTD1] - 4
				: ZSTD_compressCCtx(zc, zstd_dst, ZSTD_compressBound(DM_PAGE), cur_p, DM_PAGE, 1);
		if (ZSTD_isError(zsz) || zsz > 4100) zsz = 4100;

		row.changed = par_p ? (uint16_t) ps.changed : 0xFFFF;
		row.flags = (uint8_t) ((p % 8 == 0 ? DM_ROW_KEYFRAME : 0) | (par_p ? DM_ROW_PARENT : 0) |
							   (live && strcmp(live->family, "none") != 0 ? DM_ROW_ALLOC : 0));
		page_features(&s, a0, p, m, par_p, mod_p, m ? m->T : NULL, row.feat);

		uint8_t verified = 0;
		if (verify_page(cfg, (uint32_t) p)) {
			const dm_codec_ctx* c;
			ctx_for(best, &cx, &c);
			enc.n = 0;
			int er = dm_codec_encode(best, cur_p, c, &enc);
			int dr = er ? er : dm_codec_decode(best, enc.p, enc.n, c, decbuf);
			int ok = !dr;
			for (int i = 0; ok && i < DM_PAGE; i++) {
				if (live_p[i] && decbuf[i] != cur_p[i]) ok = 0;
			}
			if (ok) {
				verified = 1;
				st->verified++;
			}
			else {
				st->verify_failures++;
				verify_fails++;
				if (verify_fail_first < 0) verify_fail_first = p;
			}
		}
		row.flags |= verified ? DM_ROW_VERIFIED : 0;

		// the last page of each group: p % N == 0 would always be a keyframe, where up and med are
		// off
		if (use_time && liven && p % cfg->time_decode_every == cfg->time_decode_every - 1) {
			for (int k = 0; k < DM_NPRED; k++) {
				if (cost[k] >= NA && k != DM_P_RAW) continue;
				const dm_codec_ctx* c;
				ctx_for(k, &cx, &c);
				enc.n = 0;
				if (dm_codec_encode(k, cur_p, c, &enc)) continue;
				double t[TIME_RUNS];
				int okt = 1;
				for (int r = 0; r < TIME_RUNS && okt; r++) {
					double t0 = now_ns();
					okt = dm_codec_decode(k, enc.p, enc.n, c, decbuf) == DM_OK;
					t[r] = now_ns() - t0;
				}
				if (!okt) continue;
				qsort(t, TIME_RUNS, sizeof t[0], cmp_double);
				if (ntns[k] == capt[k]) {
					size_t nc = capt[k] ? capt[k] * 2 : 64;
					double* nt = realloc(tns[k], nc * sizeof *nt);
					if (!nt) {
						rc = DM_ENOMEM;
						goto out_fail;
					}
					tns[k] = nt;
					capt[k] = nc;
				}
				tns[k][ntns[k]++] = t[TIME_RUNS / 2];
			}
		}

		if (rows) {
			int rr = rows->put(rows, &row);
			if (rr) {
				rc = rr;
				goto out_fail;
			}
		}

		st->pages++;
		if (liven)
			st->live_pages++;
		else
			st->dead_pages++;
		if (zero_page) st->zero_pages++;
		st->raw_bytes += DM_PAGE;
		uint16_t bc = cost[best];
		st->cost_oracle += bc;
		uint64_t ex = DM_PAGE + 4;
		int exact_ids[] = {DM_P_ZERO, DM_P_CONST, DM_P_MODULE, DM_P_TEMPORAL,
						   DM_P_LUT,  DM_P_MATCH, DM_P_RAW};
		for (size_t q = 0; q < sizeof exact_ids / sizeof exact_ids[0]; q++) {
			if (cost[exact_ids[q]] < ex) ex = cost[exact_ids[q]];
		}
		st->cost_exact += ex;
		uint64_t zc_cost = (uint64_t) (zsz > DM_PAGE ? DM_PAGE : zsz) + 4;
		st->cost_zstd1 += zc_cost;
		st->cost_zstd1_live += liven ? zc_cost : 4;
		for (int k = 0; k < DM_NPRED; k++) st->cost_by_pred[k] += cost[k];
		st->best_count[best]++;
		if (row.changed != 0xFFFF) {
			int bucket = row.changed == 0 ? 0 : (int) floor(log2((double) row.changed)) + 1;
			if (bucket > 12) bucket = 12;
			st->changed_hist[bucket]++;
		}

		if (samples && liven && bc > (uint16_t) cfg->sample_threshold) {
			dm_sample x;
			memset(&x, 0, sizeof x);
			x.bin_id = cfg->bin_id;
			x.snap_id = cfg->snap_id;
			x.page = (uint32_t) p;
			x.family = cfg->family;
			x.best_cost = bc;
			x.best = (uint8_t) best;
			x.split = cfg->split;
			x.lag_c = (uint16_t) (m && m->has_d ? m->C : 0);
			x.lag_s = (uint16_t) (m && m->has_d ? m->S : 0);
			x.has_parent = par_p != NULL;
			memcpy(x.cur, cur_p, DM_PAGE);
			if (p > 0 && blk[p - 1] == blk[p] && blk[p] >= 0)
				memcpy(x.left, s.cur + a0 - DM_PAGE, DM_PAGE);
			if (par_p) memcpy(x.parent, par_p, DM_PAGE);
			x.has_module = mod_p != NULL;
			if (mod_p) memcpy(x.module, mod_p, DM_PAGE);
			if (samples->put(samples, &x)) {
				rc = DM_EIO;
				goto out_fail;
			}
			st->samples_written++;
			row.flags |= DM_ROW_SAMPLED;
		}
		(void) ex;
	}
	for (int k = 0; k < DM_NPRED; k++) {
		if (!ntns[k]) continue;
		qsort(tns[k], ntns[k], sizeof tns[k][0], cmp_double);
		st->decode_ns_median[k] = tns[k][ntns[k] / 2];
	}
	if (verify_fails && err) {
		err->code = DM_EINVAL;
		snprintf(
			err->msg, sizeof err->msg, "price verify: %d failures, first page %d", verify_fails,
			verify_fail_first
		);
		rc = DM_EINVAL;
	}

out_fail:
	for (int k = 0; k < DM_NPRED; k++) free(tns[k]);
	dm_buf_free(&enc);
	free(decbuf);
	free(zstd_dst);
	if (zc) ZSTD_freeCCtx(zc);
	anchor_free(&ix);
	free(blk);
	free(vm.pages);
	for (size_t k = 0; k < nreg; k++) free(regs[k].T);
	free(regs);
	free(s.cur);
	free(s.view);
	free(s.live);
	free(s.par);
	free(s.mod);
	if (rc && err && err->code == 0) {
		err->code = rc;
		strcpy(err->msg, "price: failed");
	}
	return rc;
}

// #endregion
