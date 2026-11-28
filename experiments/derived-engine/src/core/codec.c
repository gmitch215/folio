#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"
#include "zstd.h"

#if defined(__AVX2__)
	#include <immintrin.h>
#endif

// #region helpers

#define NA (DM_PAGE + 4)
#define NO_MATCH INT32_MIN
#define SPARSE_MAX 340  // v2 sparse classes 16..1024 B, caps 4..340
#define BITMAP_MAX 3032 // v2 bitmap classes 1024..3584 B, caps 472..3032 (above: materialized)

typedef struct {
	int cost;
	int k;
} plan_t;

static int tier_cost(int k) {
	if (k == 0) return 0;
	if (k <= 4) return 16;
	if (k <= 9) return 32;
	if (k <= 20) return 64;
	if (k <= 41) return 128;
	if (k <= 84) return 256;
	if (k <= 169) return 512;
	if (k <= 254) return 768;
	if (k <= 472) return 1024;
	if (k <= 984) return 1536;
	if (k <= 1496) return 2048;
	if (k <= 2008) return 2560;
	if (k <= 2520) return 3072;
	if (k <= 3032) return 3584;
	return 4096;
}

// measurement seam for the v5 parity run: charge a tier even when its payload would not fit
static int v5_tiers;

void dm_codec_internal_set_v5_tiers(int on) {
	v5_tiers = on;
}

// measurement seam: causal predictors see the real dead bytes (v5 behaviour); costs only
static int real_view;

void dm_codec_internal_set_real_view(int on) {
	real_view = on;
}

static int is_live(const uint8_t* live, int i) {
	return !live || live[i];
}

static void make_view(const uint8_t* page, const uint8_t* live, uint8_t* v) {
	for (int i = 0; i < DM_PAGE; i++) v[i] = real_view || is_live(live, i) ? page[i] : 0;
}

// #endregion

// #region zstd tier

// one context pair per thread; worker threads live as long as the daemon
static _Thread_local ZSTD_CCtx* zcc;
static _Thread_local ZSTD_DCtx* zdc;

// zstd level 1 of the page view into dst; 0 on failure
static size_t zstd_view(const uint8_t* page, const uint8_t* live, uint8_t* dst, size_t cap) {
	uint8_t v[DM_PAGE];
	make_view(page, live, v);
	if (!zcc && !(zcc = ZSTD_createCCtx())) return 0;
	size_t z = ZSTD_compressCCtx(zcc, dst, cap, v, DM_PAGE, 1);
	return ZSTD_isError(z) ? 0 : z;
}

static int plan_zstd(const uint8_t* page, const uint8_t* live, plan_t* pl) {
	uint8_t dst[DM_PAGE + 64];
	size_t z = zstd_view(page, live, dst, sizeof dst);
	pl->k = 0;
	pl->cost = z && z + 4 < NA ? (int) z + 4 : (int) NA;
	return DM_OK;
}

// #endregion

// #region bits

typedef struct {
	dm_buf* b;
	uint32_t acc;
	int nacc;
} bitw;

static int bw_bit(bitw* w, int bit) {
	w->acc = (w->acc << 1) | (uint32_t) (bit & 1);
	if (++w->nacc < 8) return DM_OK;
	uint8_t byte = (uint8_t) w->acc;
	w->acc = 0;
	w->nacc = 0;
	return dm_buf_put(w->b, &byte, 1);
}

static int bw_bits(bitw* w, uint64_t v, int n) {
	for (int j = n - 1; j >= 0; j--) {
		int r = bw_bit(w, (int) ((v >> j) & 1));
		if (r) return r;
	}
	return DM_OK;
}

static int bw_flush(bitw* w) {
	while (w->nacc) {
		int r = bw_bit(w, 0);
		if (r) return r;
	}
	return DM_OK;
}

// bit reader: acc holds nacc valid bits at the top, next is the next byte to load
typedef struct {
	const uint8_t* p;
	size_t n;
	size_t next;
	uint64_t acc;
	int nacc;
} bitr;

static inline __attribute__((always_inline)) void br_fill(bitr* r) {
	if (r->nacc <= 32 && r->next + 4 <= r->n) {
		uint32_t x = (uint32_t) r->p[r->next] << 24 | (uint32_t) r->p[r->next + 1] << 16 |
					 (uint32_t) r->p[r->next + 2] << 8 | (uint32_t) r->p[r->next + 3];
		r->acc |= (uint64_t) x << (32 - r->nacc);
		r->nacc += 32;
		r->next += 4;
		return;
	}
	while (r->nacc <= 56 && r->next < r->n) {
		r->acc |= (uint64_t) r->p[r->next++] << (56 - r->nacc);
		r->nacc += 8;
	}
}

static size_t br_pos(const bitr* r) {
	return r->next * 8 - (size_t) r->nacc;
}

static int br_bit(bitr* r) {
	if (!r->nacc) br_fill(r);
	if (!r->nacc) return -1;
	int b = (int) (r->acc >> 63);
	r->acc <<= 1;
	r->nacc--;
	return b;
}

static int br_bits(bitr* r, int n, uint64_t* v) {
	uint64_t x = 0;
	for (int j = 0; j < n; j++) {
		int b = br_bit(r);
		if (b < 0) return DM_EINVAL;
		x = (x << 1) | (uint64_t) b;
	}
	*v = x;
	return DM_OK;
}

// rice with escape: q < L is q ones, a zero, then k low bits; q >= L is L ones then B raw bits
static uint64_t rice_bits(uint64_t zz, int k, int L, int B) {
	uint64_t q = zz >> k;
	return q < (uint64_t) L ? q + 1 + (uint64_t) k : (uint64_t) L + (uint64_t) B;
}

static int rice_put(bitw* w, uint64_t zz, int k, int L, int B) {
	uint64_t q = zz >> k;
	int r;
	if (q < (uint64_t) L) {
		for (uint64_t j = 0; j < q; j++) {
			if ((r = bw_bit(w, 1))) return r;
		}
		if ((r = bw_bit(w, 0))) return r;
		uint64_t low = k ? zz & ((1ULL << k) - 1) : 0;
		return bw_bits(w, low, k);
	}
	for (int j = 0; j < L; j++) {
		if ((r = bw_bit(w, 1))) return r;
	}
	return bw_bits(w, zz, B);
}

static int rice_get_slow(bitr* r, int k, int L, int B, uint64_t* zz) {
	int q = 0;
	while (q < L) {
		int b = br_bit(r);
		if (b < 0) return DM_EINVAL;
		if (!b) break;
		q++;
	}
	if (q == L) return br_bits(r, B, zz);
	uint64_t low = 0;
	if (k) {
		int rc = br_bits(r, k, &low);
		if (rc) return rc;
	}
	*zz = ((uint64_t) q << k) | low;
	return DM_OK;
}

// the common codes come out of the accumulator in one step; anything else reads bit by bit
static inline __attribute__((always_inline)) int rice_get(
	bitr* r, int k, int L, int B, uint64_t* zz
) {
	if (r->nacc < 40) br_fill(r);
	uint64_t x = r->acc;
	int q = ~x ? __builtin_clzll(~x) : 64;
	int need = q < L ? q + 1 + k : L + B;
	if (need <= r->nacc) {
		if (q < L) {
			uint64_t low = k ? (x << (q + 1)) >> (64 - k) : 0;
			*zz = ((uint64_t) q << k) | low;
		}
		else {
			*zz = (x << L) >> (64 - B);
		}
		r->acc = need >= 64 ? 0 : x << need;
		r->nacc -= need;
		return DM_OK;
	}
	bitr t = *r;
	int rc = rice_get_slow(&t, k, L, B, zz);
	*r = t;
	return rc;
}

// #endregion

// #region byte residuals

static uint8_t zz8(uint8_t d) {
	int8_t s = (int8_t) d;
	return s >= 0 ? (uint8_t) (2 * s) : (uint8_t) (-2 * (int) s - 1);
}

static uint8_t unzz8(uint8_t z) {
	return (z & 1) ? (uint8_t) (-(int) ((z + 1) >> 1)) : (uint8_t) (z >> 1);
}

// measurement seam bits; the engine default is CROSS | KEYUM (harness.c reads DM_SEAM)
#define SEAM_BLOCK 1u // up and med read nothing below the block start (v5)
#define SEAM_CROSS 2u // stride and word predictors read earlier pages
#define SEAM_KEYUM 4u // up and med run on keyframe pages (v5 disabled them)

static unsigned seam_bits = SEAM_CROSS | SEAM_KEYUM;
static int64_t seam_lo;

void dm_codec_internal_set_seam(unsigned bits) {
	seam_bits = bits;
}

void dm_codec_internal_set_block_start(int64_t lo) {
	seam_lo = lo;
}

// byte at page offset x < 0 of an earlier page; zero below lo, left stands in when cur_mem is NULL
static uint8_t earlier(const dm_codec_ctx* c, int x, int64_t lo) {
	int64_t a = (int64_t) c->page * DM_PAGE + x;
	if (a < lo || a < 0) return 0;
	if (c->cur_mem) {
		const uint8_t* pg = dm_mem_page(c->cur_mem, (uint32_t) (a / DM_PAGE));
		return pg ? pg[a % DM_PAGE] : 0;
	}
	return c->left && x >= -DM_PAGE ? c->left[x + DM_PAGE] : 0;
}

// no read reaches before the keyframe group start
static int64_t group_floor(const dm_codec_ctx* c) {
	return (int64_t) (c->page & ~7u) * DM_PAGE;
}

// up and med: the current page, else earlier pages down to the group start (or block start under
// BLOCK)
static uint8_t causal(const uint8_t* v, const dm_codec_ctx* c, int x) {
	int64_t a = (int64_t) c->page * DM_PAGE + x;
	if ((seam_bits & SEAM_BLOCK) && a < seam_lo) return 0;
	if (x >= 0) return v[x];
	return earlier(c, x, (seam_bits & SEAM_BLOCK) ? seam_lo : group_floor(c));
}

// stride and word predictors read earlier pages only under CROSS
static uint8_t back_tap(const uint8_t* v, const dm_codec_ctx* c, int x) {
	if (x >= 0) return v[x];
	return seam_bits & SEAM_CROSS ? earlier(c, x, group_floor(c)) : 0;
}

static int keyum_ok(const dm_codec_ctx* c) {
	return (seam_bits & SEAM_KEYUM) || c->page % 8 != 0;
}

static int avail_rice(int pred, const dm_codec_ctx* c) {
	switch (pred) {
		case DM_P_TDELTA: return c->parent != NULL;
		case DM_P_STRIDE1: return 1;
		case DM_P_STRIDEC: return c->lag_c > 0;
		case DM_P_UP: return keyum_ok(c) && c->lag_s > 0;
		case DM_P_MED: return keyum_ok(c) && c->lag_s > 0 && c->lag_c > 0;
	}
	return 0;
}

static uint8_t rpred(int pred, const uint8_t* v, int i, const dm_codec_ctx* c) {
	switch (pred) {
		case DM_P_TDELTA: return c->parent[i];
		case DM_P_STRIDE1: return back_tap(v, c, i - 1);
		case DM_P_STRIDEC: return back_tap(v, c, i - c->lag_c);
		case DM_P_UP: return causal(v, c, i - c->lag_s);
		case DM_P_MED: {
			int C = c->lag_c, S = c->lag_s;
			int A = causal(v, c, i - C), B = causal(v, c, i - S), Cc = causal(v, c, i - S - C);
			int mx = A > B ? A : B, mn = A < B ? A : B;
			if (Cc >= mx) return (uint8_t) mn;
			if (Cc <= mn) return (uint8_t) mx;
			return (uint8_t) (A + B - Cc);
		}
	}
	return 0;
}

static int ref_rice8(int pred, const uint8_t* v, const dm_codec_ctx* c, plan_t* pl) {
	uint64_t hist[256] = {0};
	for (int i = 0; i < DM_PAGE; i++) {
		if (!is_live(c->live, i)) continue;
		hist[zz8((uint8_t) (v[i] - rpred(pred, v, i, c)))]++;
	}
	uint64_t best = UINT64_MAX;
	int bk = 0;
	for (int k = 0; k < 8; k++) {
		uint64_t b = 0;
		for (int z = 0; z < 256; z++) {
			if (hist[z]) b += hist[z] * rice_bits((uint64_t) z, k, 15, 8);
		}
		if (b < best) {
			best = b;
			bk = k;
		}
	}
	pl->k = bk;
	pl->cost = (int) ((best + 7) / 8) + 2;
	return DM_OK;
}

// #endregion

// #region words

static uint32_t ld32(const uint8_t* p) {
	return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

static uint64_t ld64(const uint8_t* p) {
	return (uint64_t) ld32(p) | (uint64_t) ld32(p + 4) << 32;
}

static void st32(uint8_t* p, uint32_t x) {
	for (int j = 0; j < 4; j++) p[j] = (uint8_t) (x >> (8 * j));
}

static void st64(uint8_t* p, uint64_t x) {
	st32(p, (uint32_t) x);
	st32(p + 4, (uint32_t) (x >> 32));
}

static uint64_t zz32(uint32_t d) {
	return (uint32_t) ((d << 1) ^ (uint32_t) ((int32_t) d >> 31));
}

static uint32_t unzz32(uint64_t z) {
	uint32_t u = (uint32_t) z;
	return (u >> 1) ^ (uint32_t) (-(int32_t) (u & 1));
}

static uint64_t zz64(uint64_t d) {
	return (d << 1) ^ (uint64_t) ((int64_t) d >> 63);
}

static uint64_t unzz64(uint64_t z) {
	return (z >> 1) ^ (uint64_t) (-(int64_t) (z & 1));
}

// the w bytes before word offset off; word 0 reads them from earlier pages under CROSS
static uint64_t prev_word(const uint8_t* v, const dm_codec_ctx* c, int off, int w) {
	if (off >= w) return w == 4 ? ld32(v + off - 4) : ld64(v + off - 8);
	uint64_t x = 0;
	for (int b = 0; b < w; b++) x |= (uint64_t) back_tap(v, c, off - w + b) << (8 * b);
	return x;
}

// word coders: one residual per word with any live byte, predicted by the previous word
static int word_group_live(const uint8_t* live, int off, int w) {
	for (int j = 0; j < w; j++) {
		if (is_live(live, off + j)) return 1;
	}
	return 0;
}

static int ref_word(int pred, const uint8_t* v, const dm_codec_ctx* c, plan_t* pl) {
	int w = pred == DM_P_W32 ? 4 : 8;
	int nw = DM_PAGE / w, L = w == 4 ? 31 : 63, B = w * 8;
	uint64_t* zs = malloc(sizeof(uint64_t) * (size_t) nw);
	if (!zs) return DM_ENOMEM;
	int nz = 0;
	for (int j = 0; j < nw; j++) {
		if (!word_group_live(c->live, j * w, w)) continue;
		uint64_t cur = w == 4 ? ld32(v + j * 4) : ld64(v + j * 8);
		uint64_t prev = prev_word(v, c, j * w, w);
		zs[nz++] = w == 4 ? zz32((uint32_t) (cur - prev)) : zz64(cur - prev);
	}
	uint64_t best = UINT64_MAX;
	int bk = 0;
	for (int k = 0; k < w * 8; k++) {
		uint64_t b = 0;
		for (int z = 0; z < nz; z++) b += rice_bits(zs[z], k, L, B);
		if (b < best) {
			best = b;
			bk = k;
		}
	}
	free(zs);
	pl->k = bk;
	pl->cost = (int) ((best + 7) / 8) + 2;
	return DM_OK;
}

// #endregion

// #region exact tiers

// one exception per live byte whose value differs from the base prediction; base_ok 0 means no base
static int exact_base(int pred, const dm_codec_ctx* c, int i, uint8_t cv, int* ok, uint8_t* base) {
	*ok = 1;
	*base = 0;
	int abs = (int) c->page * DM_PAGE + i;
	switch (pred) {
		case DM_P_ZERO: *base = 0; break;
		case DM_P_CONST: *base = cv; break;
		case DM_P_MODULE:
			if (c->module) *base = c->module[i];
			break;
		case DM_P_TEMPORAL:
			if (c->parent) *base = c->parent[i];
			break;
		case DM_P_LUT: {
			if (!c->lut || c->lag_c < 1) return DM_EINVAL;
			int ph = ((abs % c->lag_c) + c->lag_c) % c->lag_c;
			uint8_t pb = c->parent ? c->parent[i] : 0;
			*base = c->lut[ph * 256 + pb];
			break;
		}
		case DM_P_MATCH: {
			int64_t j = (int64_t) abs + c->match_off;
			if (!c->parent_mem || j < 0 || j >= (int64_t) c->parent_mem->size) {
				*ok = 0;
				break;
			}
			const uint8_t* pg = dm_mem_page(c->parent_mem, (uint32_t) (j / DM_PAGE));
			*base = pg ? pg[j % DM_PAGE] : 0;
			break;
		}
		default: return DM_EINVAL;
	}
	return DM_OK;
}

static int exact_avail(int pred, const dm_codec_ctx* c) {
	if (pred == DM_P_LUT) return c->lut != NULL && c->lag_c >= 1 && c->lag_c <= 8;
	if (pred == DM_P_MATCH) return c->parent_mem != NULL && c->match_off != NO_MATCH;
	return 1;
}

// returns exception count; fills offs/vals (sorted by offset) when emit is non-zero
static int exact_scan(
	int pred, const uint8_t* page, const dm_codec_ctx* c, uint8_t cv, uint16_t* offs, uint8_t* vals,
	int emit
) {
	int k = 0;
	for (int i = 0; i < DM_PAGE; i++) {
		if (!is_live(c->live, i)) continue;
		int ok;
		uint8_t base;
		exact_base(pred, c, i, cv, &ok, &base);
		if (ok && page[i] == base) continue;
		if (emit) {
			offs[k] = (uint16_t) i;
			vals[k] = page[i];
		}
		k++;
	}
	return k;
}

static uint8_t first_live(const uint8_t* page, const dm_codec_ctx* c) {
	for (int i = 0; i < DM_PAGE; i++) {
		if (is_live(c->live, i)) return page[i];
	}
	return 0;
}

// sparse payload (k <= 340): 3k bytes; bitmap payload (k > 340): 512-byte presence bitmap,
// 16 u16 exclusive superblock counts, k values. Both are padded to the tier size.
static size_t payload_used(int k) {
	return k <= SPARSE_MAX ? 3 * (size_t) k : 512 + 32 + (size_t) k;
}

// padded payload bytes for k exceptions in the exact-tier layout, -1 when k does not fit (m13.c)
int dm_codec_internal_exc_tier(int k) {
	if (k < 0 || k > BITMAP_MAX) return -1;
	int tier = tier_cost(k);
	return payload_used(k) > (size_t) tier ? -1 : tier;
}

static int ref_plan_exact(int pred, const uint8_t* page, const dm_codec_ctx* c, plan_t* pl) {
	if (pred == DM_P_LUT || pred == DM_P_MATCH) {
		if (!exact_avail(pred, c)) return DM_ENOTSUP;
	}
	uint8_t cv = pred == DM_P_CONST ? first_live(page, c) : 0;
	int k = exact_scan(pred, page, c, cv, NULL, NULL, 0);
	pl->k = k;
	if (pred == DM_P_ZERO) {
		pl->cost = k ? NA : 4;
		return DM_OK;
	}
	if (pred == DM_P_CONST) {
		pl->cost = k ? NA : 8;
		return DM_OK;
	}
	if (k > BITMAP_MAX && !v5_tiers) {
		pl->cost = NA;
		return DM_OK;
	}
	int tier = tier_cost(k);
	if (payload_used(k) > (size_t) tier) {
		pl->cost = NA;
		return DM_OK;
	}
	pl->cost = tier + (pred == DM_P_MATCH ? 8 : 4);
	return DM_OK;
}

// #endregion

// #region plan

static int ref_plan(int pred, const uint8_t* page, const dm_codec_ctx* c, plan_t* pl) {
	pl->cost = NA;
	pl->k = 0;
	if (pred < 0 || pred >= DM_NPRED) return DM_EINVAL;
	if (pred == DM_P_RAW) {
		pl->cost = NA;
		return DM_OK;
	}
	if (pred == DM_P_ZSTD1) return plan_zstd(page, c->live, pl);
	if (pred == DM_P_ZERO || pred == DM_P_CONST || pred == DM_P_MODULE || pred == DM_P_TEMPORAL ||
		pred == DM_P_LUT || pred == DM_P_MATCH) {
		return ref_plan_exact(pred, page, c, pl);
	}
	uint8_t v[DM_PAGE];
	make_view(page, c->live, v);
	if (pred == DM_P_W32 || pred == DM_P_W64) return ref_word(pred, v, c, pl);
	if (!avail_rice(pred, c)) return DM_OK;
	return ref_rice8(pred, v, c, pl);
}

// per-byte reference of the cost model, for the parity checks (price.c, test_codec.c)
int dm_codec_internal_reference_cost(int pred, const uint8_t* page, const dm_codec_ctx* c) {
	if (!page || !c) return NA;
	plan_t pl;
	if (ref_plan(pred, page, c, &pl)) return NA;
	return pl.cost;
}

// #endregion

// #region page facts

// what every predictor of one page shares: live bit masks and the dead-bytes-zero view
typedef struct {
	const uint8_t* live; // NULL when every byte is live
	uint32_t lm[DM_PAGE / 32];
	int liven;
	const uint8_t* page;
	const uint8_t* v;
	uint8_t vbuf[DM_PAGE];
} facts;

static void facts_init(facts* f, const uint8_t* page, const dm_codec_ctx* c) {
	f->page = page;
	f->v = NULL;
	f->live = NULL;
	f->liven = DM_PAGE;
	memset(f->lm, 0xFF, sizeof f->lm);
	if (!c->live) return;
	int n = 0;
#if defined(__AVX2__)
	const __m256i zero = _mm256_setzero_si256();
	for (int b = 0; b < DM_PAGE / 32; b++) {
		__m256i x = _mm256_loadu_si256((const __m256i*) (c->live + 32 * b));
		uint32_t m = ~(uint32_t) _mm256_movemask_epi8(_mm256_cmpeq_epi8(x, zero));
		f->lm[b] = m;
		n += __builtin_popcount(m);
	}
#else
	for (int b = 0; b < DM_PAGE / 32; b++) {
		uint32_t m = 0;
		for (int j = 0; j < 32; j++) m |= (uint32_t) (c->live[32 * b + j] != 0) << j;
		f->lm[b] = m;
		n += __builtin_popcount(m);
	}
#endif
	f->liven = n;
	if (n != DM_PAGE) f->live = c->live;
}

// the page with dead bytes zeroed (the page itself when all are live or under the real-view seam)
static const uint8_t* facts_view(facts* f) {
	if (f->v) return f->v;
	if (!f->live || real_view) return f->v = f->page;
#if defined(__AVX2__)
	const __m256i zero = _mm256_setzero_si256();
	for (int b = 0; b < DM_PAGE; b += 32) {
		__m256i x = _mm256_loadu_si256((const __m256i*) (f->page + b));
		__m256i l = _mm256_loadu_si256((const __m256i*) (f->live + b));
		_mm256_storeu_si256(
			(__m256i*) (f->vbuf + b), _mm256_andnot_si256(_mm256_cmpeq_epi8(l, zero), x)
		);
	}
#else
	for (int i = 0; i < DM_PAGE; i++) f->vbuf[i] = f->live[i] ? f->page[i] : 0;
#endif
	return f->v = f->vbuf;
}

// #endregion

// #region kernels

// live positions where a and b differ; stops early once the count passes cap
static int count_diff(const uint8_t* a, const uint8_t* b, const uint32_t* lm, int cap) {
	int n = 0;
#if defined(__AVX2__)
	for (int blk = 0; blk < DM_PAGE / 32; blk++) {
		__m256i x = _mm256_loadu_si256((const __m256i*) (a + 32 * blk));
		__m256i y = _mm256_loadu_si256((const __m256i*) (b + 32 * blk));
		uint32_t ne = ~(uint32_t) _mm256_movemask_epi8(_mm256_cmpeq_epi8(x, y));
		if (lm) ne &= lm[blk];
		n += __builtin_popcount(ne);
		if (n > cap) return n;
	}
#else
	for (int blk = 0; blk < DM_PAGE / 32; blk++) {
		uint32_t ne = 0;
		for (int j = 0; j < 32; j++) ne |= (uint32_t) (a[32 * blk + j] != b[32 * blk + j]) << j;
		if (lm) ne &= lm[blk];
		n += __builtin_popcount(ne);
		if (n > cap) return n;
	}
#endif
	return n;
}

static int count_diff_const(const uint8_t* a, uint8_t cv, const uint32_t* lm, int cap) {
	uint8_t b[32];
	memset(b, cv, sizeof b);
	int n = 0;
#if defined(__AVX2__)
	__m256i y = _mm256_loadu_si256((const __m256i*) b);
	for (int blk = 0; blk < DM_PAGE / 32; blk++) {
		__m256i x = _mm256_loadu_si256((const __m256i*) (a + 32 * blk));
		uint32_t ne = ~(uint32_t) _mm256_movemask_epi8(_mm256_cmpeq_epi8(x, y));
		if (lm) ne &= lm[blk];
		n += __builtin_popcount(ne);
		if (n > cap) return n;
	}
#else
	for (int blk = 0; blk < DM_PAGE / 32; blk++) {
		uint32_t ne = 0;
		for (int j = 0; j < 32; j++) ne |= (uint32_t) (a[32 * blk + j] != cv) << j;
		if (lm) ne &= lm[blk];
		n += __builtin_popcount(ne);
		if (n > cap) return n;
	}
#endif
	return n;
}

// histogram of zigzag(v - ref) over live bytes
static void resid_hist(
	const uint8_t* v, const uint8_t* ref, const uint8_t* live, int liven, uint32_t* h
) {
	uint32_t t[4][256];
	memset(t, 0, sizeof t);
	uint32_t zc = 0;
#if defined(__AVX2__)
	const __m256i zero = _mm256_setzero_si256();
	for (int b = 0; b < DM_PAGE; b += 32) {
		__m256i d = _mm256_sub_epi8(
			_mm256_loadu_si256((const __m256i*) (v + b)),
			_mm256_loadu_si256((const __m256i*) (ref + b))
		);
		__m256i z = _mm256_xor_si256(_mm256_add_epi8(d, d), _mm256_cmpgt_epi8(zero, d));
		if (live) {
			__m256i l = _mm256_loadu_si256((const __m256i*) (live + b));
			z = _mm256_andnot_si256(_mm256_cmpeq_epi8(l, zero), z);
		}
		if (_mm256_testz_si256(z, z)) {
			zc += 32;
			continue;
		}
		uint8_t tmp[32];
		_mm256_storeu_si256((__m256i*) tmp, z);
		for (int q = 0; q < 32; q += 4) {
			t[0][tmp[q]]++;
			t[1][tmp[q + 1]]++;
			t[2][tmp[q + 2]]++;
			t[3][tmp[q + 3]]++;
		}
	}
#else
	for (int i = 0; i < DM_PAGE; i++) {
		uint8_t z = live && !live[i] ? 0 : zz8((uint8_t) (v[i] - ref[i]));
		t[i & 3][z]++;
	}
#endif
	for (int z = 0; z < 256; z++) h[z] = t[0][z] + t[1][z] + t[2][z] + t[3][z];
	h[0] += zc;
	if (live) h[0] -= (uint32_t) (DM_PAGE - liven);
}

// LOCO-I median predictor of three tap windows
static void med_pred(const uint8_t* A, const uint8_t* B, const uint8_t* Cc, uint8_t* out) {
#if defined(__AVX2__)
	for (int b = 0; b < DM_PAGE; b += 32) {
		__m256i a = _mm256_loadu_si256((const __m256i*) (A + b));
		__m256i bb = _mm256_loadu_si256((const __m256i*) (B + b));
		__m256i c = _mm256_loadu_si256((const __m256i*) (Cc + b));
		__m256i mx = _mm256_max_epu8(a, bb), mn = _mm256_min_epu8(a, bb);
		__m256i ge = _mm256_cmpeq_epi8(_mm256_max_epu8(c, mx), c);
		__m256i le = _mm256_cmpeq_epi8(_mm256_min_epu8(c, mn), c);
		__m256i grad = _mm256_sub_epi8(_mm256_add_epi8(a, bb), c);
		__m256i r = _mm256_blendv_epi8(_mm256_blendv_epi8(grad, mx, le), mn, ge);
		_mm256_storeu_si256((__m256i*) (out + b), r);
	}
#else
	for (int i = 0; i < DM_PAGE; i++) {
		int a = A[i], b = B[i], c = Cc[i];
		int mx = a > b ? a : b, mn = a < b ? a : b;
		out[i] = c >= mx ? (uint8_t) mn : c <= mn ? (uint8_t) mx : (uint8_t) (a + b - c);
	}
#endif
}

// w[i] = the tap at page offset i - lag: the view for offsets >= 0, earlier pages below (read
// through cur_mem, else the one left page), zero under lo; early 0 reads no earlier page;
// floor_cur applies lo to offsets inside the page too
static void window(
	const dm_codec_ctx* c, const uint8_t* v, int lag, int early, int64_t lo, int floor_cur,
	uint8_t* w
) {
	int64_t ps = (int64_t) c->page * DM_PAGE;
	int head = lag < DM_PAGE ? lag : DM_PAGE;
	int i = 0;
	while (i < head) {
		int64_t a = ps + i - lag;
		int x = i - lag;
		int n;
		if (!early) {
			n = head - i;
			memset(w + i, 0, (size_t) n);
		}
		else if (a < lo || a < 0) {
			int64_t t = lo > 0 ? lo : 0;
			int64_t run = t - a;
			n = run < head - i ? (int) run : head - i;
			memset(w + i, 0, (size_t) n);
		}
		else if (c->cur_mem) {
			int off = (int) (a % DM_PAGE);
			n = DM_PAGE - off < head - i ? DM_PAGE - off : head - i;
			const uint8_t* src = dm_mem_page(c->cur_mem, (uint32_t) (a / DM_PAGE));
			if (src)
				memcpy(w + i, src + off, (size_t) n);
			else
				memset(w + i, 0, (size_t) n);
		}
		else if (c->left && x >= -DM_PAGE) {
			n = -x < head - i ? -x : head - i;
			memcpy(w + i, c->left + x + DM_PAGE, (size_t) n);
		}
		else {
			n = x < -DM_PAGE ? -DM_PAGE - x : -x;
			if (n > head - i) n = head - i;
			memset(w + i, 0, (size_t) n);
		}
		i += n;
	}
	if (lag >= DM_PAGE) return;
	int cnt = DM_PAGE - lag;
	int zx = 0;
	if (floor_cur && lo > ps) zx = lo - ps < cnt ? (int) (lo - ps) : cnt;
	memset(w + lag, 0, (size_t) zx);
	memcpy(w + lag + zx, v + zx, (size_t) (cnt - zx));
}

// #endregion

// #region fast plan

static int exact_cost_k(int pred, int k, plan_t* pl) {
	pl->k = k;
	if (pred == DM_P_ZERO) {
		pl->cost = k ? NA : 4;
		return DM_OK;
	}
	if (pred == DM_P_CONST) {
		pl->cost = k ? NA : 8;
		return DM_OK;
	}
	pl->cost = NA;
	if (k > BITMAP_MAX && !v5_tiers) return DM_OK;
	int tier = tier_cost(k);
	if (payload_used(k) > (size_t) tier) return DM_OK;
	pl->cost = tier + (pred == DM_P_MATCH ? 8 : 4);
	return DM_OK;
}

static int lut_diff(const uint8_t* page, const dm_codec_ctx* c, const uint8_t* live, int cap) {
	int C = c->lag_c;
	int ph0 = (int) (((uint64_t) c->page * DM_PAGE) % (uint64_t) C);
	const uint8_t* par = c->parent;
	int n = 0;
	for (int q = 0; q < C; q++) {
		const uint8_t* tab = c->lut + (size_t) ((ph0 + q) % C) * 256;
		for (int j = q; j < DM_PAGE; j += C) {
			uint8_t pb = par ? par[j] : 0;
			n += (page[j] != tab[pb]) & (live ? live[j] != 0 : 1);
		}
		if (n > cap) return n;
	}
	return n;
}

// the parent bytes the match predictor reads for this page; fills only [*i0, *i1), the in-range
// part
static void match_window(const dm_codec_ctx* c, uint8_t* bw, int* i0, int* i1) {
	int64_t j0 = (int64_t) c->page * DM_PAGE + c->match_off;
	int64_t size = (int64_t) c->parent_mem->size;
	int lo = j0 >= 0 ? 0 : -j0 < DM_PAGE ? (int) -j0 : DM_PAGE;
	int64_t e = size - j0;
	int hi = e <= 0 ? 0 : e < DM_PAGE ? (int) e : DM_PAGE;
	if (hi < lo) hi = lo;
	for (int i = lo; i < hi;) {
		int64_t j = j0 + i;
		int off = (int) (j % DM_PAGE);
		int n = DM_PAGE - off < hi - i ? DM_PAGE - off : hi - i;
		const uint8_t* src = dm_mem_page(c->parent_mem, (uint32_t) (j / DM_PAGE));
		if (src)
			memcpy(bw + i, src + off, (size_t) n);
		else
			memset(bw + i, 0, (size_t) n);
		i += n;
	}
	*i0 = lo;
	*i1 = hi;
}

static int match_diff(const uint8_t* page, const dm_codec_ctx* c, const uint32_t* lm, int cap) {
	uint8_t bw[DM_PAGE];
	int i0, i1;
	match_window(c, bw, &i0, &i1);
	for (int i = 0; i < i0; i++) bw[i] = page[i] ^ 1;
	for (int i = i1; i < DM_PAGE; i++) bw[i] = page[i] ^ 1;
	return count_diff(page, bw, lm, cap);
}

static int first_live_f(const facts* f) {
	for (int b = 0; b < DM_PAGE / 32; b++) {
		if (f->lm[b]) return f->page[32 * b + __builtin_ctz(f->lm[b])];
	}
	return 0;
}

static int plan_exact_f(int pred, facts* f, const dm_codec_ctx* c, plan_t* pl) {
	pl->cost = NA;
	pl->k = 0;
	if ((pred == DM_P_LUT || pred == DM_P_MATCH) && !exact_avail(pred, c)) return DM_ENOTSUP;
	const uint8_t* page = f->page;
	const uint32_t* lm = f->live ? f->lm : NULL;
	int cap = v5_tiers ? DM_PAGE : BITMAP_MAX;
	int k;
	switch (pred) {
		case DM_P_ZERO: k = count_diff_const(page, 0, lm, 0); break;
		case DM_P_CONST: k = count_diff_const(page, (uint8_t) first_live_f(f), lm, 0); break;
		case DM_P_MODULE:
			k = c->module ? count_diff(page, c->module, lm, cap)
						  : count_diff_const(page, 0, lm, cap);
			break;
		case DM_P_TEMPORAL:
			k = c->parent ? count_diff(page, c->parent, lm, cap)
						  : count_diff_const(page, 0, lm, cap);
			break;
		case DM_P_LUT: k = lut_diff(page, c, f->live, cap); break;
		default: k = match_diff(page, c, lm, cap); break;
	}
	return exact_cost_k(pred, k, pl);
}

static int plan_rice8_f(int pred, facts* f, const dm_codec_ctx* c, plan_t* pl) {
	const uint8_t* v = facts_view(f);
	uint8_t b1[DM_PAGE], b2[DM_PAGE], b3[DM_PAGE], b4[DM_PAGE];
	const uint8_t* ref = NULL;
	int64_t gf = group_floor(c);
	int cross = (seam_bits & SEAM_CROSS) != 0, blk = (seam_bits & SEAM_BLOCK) != 0;
	int64_t clo = blk ? seam_lo : gf;
	switch (pred) {
		case DM_P_TDELTA: ref = c->parent; break;
		case DM_P_STRIDE1:
			window(c, v, 1, cross, gf, 0, b1);
			ref = b1;
			break;
		case DM_P_STRIDEC:
			window(c, v, c->lag_c, cross, gf, 0, b1);
			ref = b1;
			break;
		case DM_P_UP:
			window(c, v, c->lag_s, 1, clo, blk, b1);
			ref = b1;
			break;
		default:
			window(c, v, c->lag_c, 1, clo, blk, b1);
			window(c, v, c->lag_s, 1, clo, blk, b2);
			window(c, v, c->lag_s + c->lag_c, 1, clo, blk, b3);
			med_pred(b1, b2, b3, b4);
			ref = b4;
	}
	uint32_t hist[256];
	resid_hist(v, ref, f->live, f->liven, hist);
	int nz[256], n = 0;
	for (int z = 0; z < 256; z++) {
		if (hist[z]) nz[n++] = z;
	}
	uint64_t best = UINT64_MAX;
	int bk = 0;
	for (int k = 0; k < 8; k++) {
		uint64_t b = 0;
		for (int q = 0; q < n; q++)
			b += (uint64_t) hist[nz[q]] * rice_bits((uint64_t) nz[q], k, 15, 8);
		if (b < best) {
			best = b;
			bk = k;
		}
	}
	pl->k = bk;
	pl->cost = (int) ((best + 7) / 8) + 2;
	return DM_OK;
}

// z buckets: exact below 64, then 5 mantissa bits under the leading bit, so every threshold
// t << k with t < 64 is a bucket boundary and "count below" is a prefix sum
#define NBUCKET (64 + 58 * 32)

static int bucket_of(uint64_t x) {
	if (x < 64) return (int) x;
	int e = 63 - __builtin_clzll(x);
	return 64 + (e - 6) * 32 + (int) ((x >> (e - 5)) & 31);
}

// words with z < t << k
static uint64_t below(const uint32_t* cum, int maxb, uint32_t total, int t, int k) {
	uint64_t x = (uint64_t) t << k;
	if ((x >> k) != (uint64_t) t) return total;
	int b = bucket_of(x);
	return b <= maxb + 1 ? cum[b] : total;
}

static int plan_word_f(int pred, facts* f, const dm_codec_ctx* c, plan_t* pl) {
	const uint8_t* v = facts_view(f);
	int w = pred == DM_P_W32 ? 4 : 8;
	int nw = DM_PAGE / w, L = w == 4 ? 31 : 63, B = w * 8;
	uint32_t hb[NBUCKET];
	memset(hb, 0, sizeof hb);
	uint32_t total = 0, zc = 0;
	int maxb = 0;
	for (int j = 0; j < nw; j++) {
		if (f->live) {
			const uint8_t* lv = f->live + j * w;
			if (!(w == 4 ? ld32(lv) != 0 : ld64(lv) != 0)) continue;
		}
		uint64_t cur = w == 4 ? ld32(v + j * 4) : ld64(v + j * 8);
		uint64_t prev =
			j ? (w == 4 ? ld32(v + j * 4 - 4) : ld64(v + j * 8 - 8)) : prev_word(v, c, 0, w);
		uint64_t z = w == 4 ? zz32((uint32_t) (cur - prev)) : zz64(cur - prev);
		total++;
		if (!z) {
			zc++;
			continue;
		}
		int b = bucket_of(z);
		hb[b]++;
		if (b > maxb) maxb = b;
	}
	hb[0] += zc;
	uint32_t cum[NBUCKET + 1];
	cum[0] = 0;
	for (int b = 0; b <= maxb; b++) cum[b + 1] = cum[b] + hb[b];
	uint64_t best = UINT64_MAX;
	int bk = 0;
	for (int k = 0; k < B; k++) {
		if (best != UINT64_MAX && (uint64_t) total * (uint64_t) (k + 1) >= best) break;
		uint64_t lk = below(cum, maxb, total, L, k);
		uint64_t sq = 0;
		for (int t = 1; t < L; t++) {
			uint64_t nt = below(cum, maxb, total, t, k);
			if (nt >= lk) break;
			sq += lk - nt;
		}
		uint64_t bits = lk * (uint64_t) (1 + k) + (uint64_t) (total - lk) * (uint64_t) (L + B) + sq;
		if (bits < best) {
			best = bits;
			bk = k;
		}
	}
	pl->k = bk;
	pl->cost = (int) ((best + 7) / 8) + 2;
	return DM_OK;
}

static int plan_f(int pred, facts* f, const dm_codec_ctx* c, plan_t* pl) {
	pl->cost = NA;
	pl->k = 0;
	if (pred < 0 || pred >= DM_NPRED) return DM_EINVAL;
	if (pred == DM_P_RAW) return DM_OK;
	if (pred == DM_P_ZSTD1) return plan_zstd(f->page, c->live, pl);
	if (pred == DM_P_ZERO || pred == DM_P_CONST || pred == DM_P_MODULE || pred == DM_P_TEMPORAL ||
		pred == DM_P_LUT || pred == DM_P_MATCH) {
		return plan_exact_f(pred, f, c, pl);
	}
	if (pred == DM_P_W32 || pred == DM_P_W64) return plan_word_f(pred, f, c, pl);
	if (!avail_rice(pred, c)) return DM_OK;
	return plan_rice8_f(pred, f, c, pl);
}

static int plan(int pred, const uint8_t* page, const dm_codec_ctx* c, plan_t* pl) {
	facts f;
	facts_init(&f, page, c);
	return plan_f(pred, &f, c, pl);
}

int dm_codec_cost(int pred, const uint8_t* page, const dm_codec_ctx* c) {
	if (!page || !c) return NA;
	plan_t pl;
	if (plan(pred, page, c, &pl)) return NA;
	return pl.cost;
}

// every predictor but raw for one page, sharing the page facts; equals dm_codec_cost per
// predictor, with the lut and match contexts differing from base only in their own fields
void dm_codec_internal_cost_all(
	const uint8_t* page, const dm_codec_ctx* base, const dm_codec_ctx* lut,
	const dm_codec_ctx* match, uint16_t cost[DM_NPRED]
) {
	facts f;
	facts_init(&f, page, base);
	for (int k = 0; k < DM_NPRED; k++) cost[k] = NA;
	for (int k = 0; k < DM_NPRED; k++) {
		if (k == DM_P_RAW) continue;
		const dm_codec_ctx* c = k == DM_P_LUT ? lut : k == DM_P_MATCH ? match : base;
		plan_t pl;
		if (plan_f(k, &f, c, &pl)) continue;
		cost[k] = (uint16_t) (pl.cost > NA ? NA : pl.cost);
	}
}

// #endregion

// #region encode

static int put_header(dm_buf* out, int pred, int k) {
	uint8_t h[4] = {(uint8_t) pred, 0, (uint8_t) k, (uint8_t) (k >> 8)};
	return dm_buf_put(out, h, 4);
}

static int encode_exact(
	int pred, const uint8_t* page, const dm_codec_ctx* c, plan_t* pl, dm_buf* out
) {
	uint8_t cv = pred == DM_P_CONST ? first_live(page, c) : 0;
	if (pred == DM_P_ZERO || pred == DM_P_CONST) {
		uint8_t h[8] = {(uint8_t) pred, cv, 0, 0, 0, 0, 0, 0};
		return dm_buf_put(out, h, pred == DM_P_ZERO ? 4 : 8);
	}
	int k = pl->k;
	uint16_t* offs = malloc(sizeof(uint16_t) * (size_t) (k ? k : 1));
	uint8_t* vals = malloc((size_t) (k ? k : 1));
	if (!offs || !vals) {
		free(offs);
		free(vals);
		return DM_ENOMEM;
	}
	exact_scan(pred, page, c, cv, offs, vals, 1);
	int r = put_header(out, pred, k);
	if (pred == DM_P_MATCH && !r) {
		uint8_t m[4];
		st32(m, (uint32_t) c->match_off);
		r = dm_buf_put(out, m, 4);
	}
	int tier = tier_cost(k);
	size_t used = payload_used(k);
	if (!r && k <= SPARSE_MAX) {
		for (int j = 0; !r && j < k; j++) {
			uint8_t o[2] = {(uint8_t) offs[j], (uint8_t) (offs[j] >> 8)};
			r = dm_buf_put(out, o, 2);
		}
		for (int j = 0; !r && j < k; j++) r = dm_buf_put(out, &vals[j], 1);
	}
	else if (!r) {
		uint8_t bm[512] = {0};
		uint16_t cnt[16] = {0}, pre[16];
		for (int j = 0; j < k; j++) {
			bm[offs[j] >> 3] |= (uint8_t) (1u << (offs[j] & 7));
			cnt[offs[j] >> 8]++;
		}
		uint16_t run = 0;
		for (int s = 0; s < 16; s++) {
			pre[s] = run;
			run += cnt[s];
		}
		uint8_t pb[32];
		for (int s = 0; s < 16; s++) {
			pb[2 * s] = (uint8_t) pre[s];
			pb[2 * s + 1] = (uint8_t) (pre[s] >> 8);
		}
		r = dm_buf_put(out, bm, 512);
		if (!r) r = dm_buf_put(out, pb, 32);
		if (!r) r = dm_buf_put(out, vals, (size_t) k);
	}
	uint8_t zero[DM_PAGE] = {0};
	for (int pad = tier - (int) used; !r && pad > 0; pad -= DM_PAGE) {
		r = dm_buf_put(out, zero, pad < DM_PAGE ? (size_t) pad : DM_PAGE);
	}
	free(offs);
	free(vals);
	return r;
}

static int encode_rice8(
	int pred, const uint8_t* v, const dm_codec_ctx* c, plan_t* pl, dm_buf* out
) {
	uint8_t h[2] = {(uint8_t) pred, (uint8_t) pl->k};
	int r = dm_buf_put(out, h, 2);
	bitw w = {out, 0, 0};
	for (int i = 0; !r && i < DM_PAGE; i++) {
		if (!is_live(c->live, i)) continue;
		uint8_t z = zz8((uint8_t) (v[i] - rpred(pred, v, i, c)));
		r = rice_put(&w, z, pl->k, 15, 8);
	}
	if (!r) r = bw_flush(&w);
	return r;
}

static int encode_word(int pred, const uint8_t* v, const dm_codec_ctx* c, plan_t* pl, dm_buf* out) {
	int w = pred == DM_P_W32 ? 4 : 8;
	int nw = DM_PAGE / w, L = w == 4 ? 31 : 63, B = w * 8;
	uint8_t h[2] = {(uint8_t) pred, (uint8_t) pl->k};
	int r = dm_buf_put(out, h, 2);
	bitw bw = {out, 0, 0};
	for (int j = 0; !r && j < nw; j++) {
		if (!word_group_live(c->live, j * w, w)) continue;
		uint64_t cur = w == 4 ? ld32(v + j * 4) : ld64(v + j * 8);
		uint64_t prev = prev_word(v, c, j * w, w);
		uint64_t z = w == 4 ? zz32((uint32_t) (cur - prev)) : zz64(cur - prev);
		r = rice_put(&bw, z, pl->k, L, B);
	}
	if (!r) r = bw_flush(&bw);
	return r;
}

int dm_codec_encode(int pred, const uint8_t* page, const dm_codec_ctx* c, dm_buf* out) {
	if (!page || !c || !out) return DM_EINVAL;
	plan_t pl;
	int r = plan(pred, page, c, &pl);
	if (r) return r;
	if (pl.cost == NA && pred != DM_P_RAW) return DM_ENOTSUP;
	if (pred == DM_P_RAW) {
		uint8_t v[DM_PAGE];
		make_view(page, c->live, v);
		uint8_t h[4] = {(uint8_t) DM_P_RAW, 0, 0, 0};
		r = dm_buf_put(out, h, 4);
		return r ? r : dm_buf_put(out, v, DM_PAGE);
	}
	if (pred == DM_P_ZSTD1) {
		uint8_t dst[DM_PAGE + 64];
		size_t z = zstd_view(page, c->live, dst, sizeof dst);
		if (!z) return DM_ENOTSUP;
		r = put_header(out, pred, 0);
		return r ? r : dm_buf_put(out, dst, z);
	}
	if (pred == DM_P_ZERO || pred == DM_P_CONST || pred == DM_P_MODULE || pred == DM_P_TEMPORAL ||
		pred == DM_P_LUT || pred == DM_P_MATCH) {
		return encode_exact(pred, page, c, &pl, out);
	}
	uint8_t v[DM_PAGE];
	make_view(page, c->live, v);
	if (pred == DM_P_W32 || pred == DM_P_W64) return encode_word(pred, v, c, &pl, out);
	return encode_rice8(pred, v, c, &pl, out);
}

// #endregion

// #region decode

// the base prediction of an exact tier for every position of the page (match: zero outside the
// parent)
static void exact_fill(int pred, const dm_codec_ctx* c, uint8_t* page) {
	switch (pred) {
		case DM_P_MODULE:
			if (c->module)
				memcpy(page, c->module, DM_PAGE);
			else
				memset(page, 0, DM_PAGE);
			break;
		case DM_P_TEMPORAL:
			if (c->parent)
				memcpy(page, c->parent, DM_PAGE);
			else
				memset(page, 0, DM_PAGE);
			break;
		case DM_P_LUT: {
			int C = c->lag_c;
			int ph0 = (int) (((uint64_t) c->page * DM_PAGE) % (uint64_t) C);
			for (int q = 0; q < C; q++) {
				const uint8_t* tab = c->lut + (size_t) ((ph0 + q) % C) * 256;
				for (int j = q; j < DM_PAGE; j += C) page[j] = tab[c->parent ? c->parent[j] : 0];
			}
			break;
		}
		default: {
			int i0, i1;
			match_window(c, page, &i0, &i1);
			memset(page, 0, (size_t) i0);
			memset(page + i1, 0, (size_t) (DM_PAGE - i1));
		}
	}
}

static int decode_exact(
	int pred, const uint8_t* enc, size_t n, const dm_codec_ctx* c, uint8_t* page
) {
	if (n < 4) return DM_EINVAL;
	if (enc[0] != pred) return DM_EINVAL;
	if (pred == DM_P_ZERO) {
		if (n != 4) return DM_EINVAL;
		memset(page, 0, DM_PAGE);
		return DM_OK;
	}
	if (pred == DM_P_CONST) {
		if (n != 8) return DM_EINVAL;
		for (int i = 0; i < DM_PAGE; i++) page[i] = is_live(c->live, i) ? enc[1] : 0;
		return DM_OK;
	}
	size_t hdr = pred == DM_P_MATCH ? 8 : 4;
	if (n < hdr) return DM_EINVAL;
	int k = enc[2] | enc[3] << 8;
	if (k > BITMAP_MAX) return DM_EINVAL;
	int tier = tier_cost(k);
	if (n != hdr + (size_t) tier) return DM_EINVAL;
	if (!exact_avail(pred, c)) return DM_EINVAL;
	dm_codec_ctx cc = *c;
	if (pred == DM_P_MATCH) cc.match_off = (int32_t) ld32(enc + 4);
	const uint8_t* body = enc + hdr;
	uint16_t eo[DM_PAGE];
	const uint8_t* vals;
	int rc = DM_OK;
	if (k <= SPARSE_MAX) {
		vals = body + 2 * (size_t) k;
		int prev = -1;
		for (int j = 0; j < k; j++) {
			int o = body[2 * j] | body[2 * j + 1] << 8;
			if (o <= prev || o >= DM_PAGE || !is_live(c->live, o)) rc = DM_EINVAL;
			eo[j] = (uint16_t) o;
			prev = o;
		}
	}
	else {
		const uint8_t *bm = body, *pb = body + 512;
		vals = body + 544;
		int cnt = 0;
		for (int i = 0; i < DM_PAGE && !rc; i++) {
			if (!((bm[i >> 3] >> (i & 7)) & 1)) continue;
			if (!is_live(c->live, i) || cnt >= k) {
				rc = DM_EINVAL;
				break;
			}
			eo[cnt++] = (uint16_t) i;
		}
		if (!rc && cnt != k) rc = DM_EINVAL;
		if (!rc) {
			int run = 0, idx = 0;
			for (int s = 0; s < 16 && !rc; s++) {
				int stored = pb[2 * s] | pb[2 * s + 1] << 8;
				if (stored != run) rc = DM_EINVAL;
				while (idx < k && eo[idx] < (s + 1) * 256) {
					idx++;
					run++;
				}
			}
		}
	}
	if (rc) return rc;
	exact_fill(pred, &cc, page);
	if (c->live) {
		for (int i = 0; i < DM_PAGE; i++)
			page[i] = (uint8_t) (page[i] & (uint8_t) (0 - (c->live[i] != 0)));
	}
	for (int j = 0; j < k; j++) page[eo[j]] = vals[j];
	return DM_OK;
}

static int decode_rice8(
	int pred, const uint8_t* enc, size_t n, const dm_codec_ctx* c, uint8_t* page
) {
	if (n < 2 || enc[0] != pred) return DM_EINVAL;
	if (!avail_rice(pred, c)) return DM_EINVAL;
	int k = enc[1];
	if (k > 7) return DM_EINVAL;
	memset(page, 0, DM_PAGE);
	bitr r = {.p = enc + 2, .n = n - 2};
	if (seam_bits & SEAM_BLOCK) {
		for (int i = 0; i < DM_PAGE; i++) {
			if (!is_live(c->live, i)) continue;
			uint64_t z;
			int rc = rice_get(&r, k, 15, 8, &z);
			if (rc) return rc;
			page[i] = (uint8_t) (rpred(pred, page, i, c) + unzz8((uint8_t) z));
		}
	}
	else {
		// taps that reach before the page come from windows made up front; the rest read the page
		uint8_t h1[DM_PAGE], h2[DM_PAGE], h3[DM_PAGE];
		int lag1 = 0, lag2 = 0, lag3 = 0;
		int64_t gf = group_floor(c);
		int cross = (seam_bits & SEAM_CROSS) != 0;
		if (pred == DM_P_STRIDE1 || pred == DM_P_STRIDEC) {
			lag1 = pred == DM_P_STRIDE1 ? 1 : c->lag_c;
			window(c, page, lag1, cross, gf, 0, h1);
		}
		else if (pred == DM_P_UP) {
			lag1 = c->lag_s;
			window(c, page, lag1, 1, gf, 0, h1);
		}
		else if (pred == DM_P_MED) {
			lag1 = c->lag_c;
			lag2 = c->lag_s;
			lag3 = c->lag_s + c->lag_c;
			window(c, page, lag1, 1, gf, 0, h1);
			window(c, page, lag2, 1, gf, 0, h2);
			window(c, page, lag3, 1, gf, 0, h3);
		}
		for (int i = 0; i < DM_PAGE; i++) {
			if (!is_live(c->live, i)) continue;
			uint64_t z;
			int rc = rice_get(&r, k, 15, 8, &z);
			if (rc) return rc;
			uint8_t pv;
			if (pred == DM_P_TDELTA) {
				pv = c->parent[i];
			}
			else if (pred != DM_P_MED) {
				pv = i >= lag1 ? page[i - lag1] : h1[i];
			}
			else {
				int A = i >= lag1 ? page[i - lag1] : h1[i];
				int B = i >= lag2 ? page[i - lag2] : h2[i];
				int Cc = i >= lag3 ? page[i - lag3] : h3[i];
				int mx = A > B ? A : B, mn = A < B ? A : B;
				pv = Cc >= mx ? (uint8_t) mn : Cc <= mn ? (uint8_t) mx : (uint8_t) (A + B - Cc);
			}
			page[i] = (uint8_t) (pv + unzz8((uint8_t) z));
		}
	}
	size_t used = (br_pos(&r) + 7) / 8;
	if (used != n - 2) return DM_EINVAL;
	return DM_OK;
}

static int decode_word(
	int pred, const uint8_t* enc, size_t n, const dm_codec_ctx* c, uint8_t* page
) {
	int w = pred == DM_P_W32 ? 4 : 8;
	int nw = DM_PAGE / w, L = w == 4 ? 31 : 63, B = w * 8;
	if (n < 2 || enc[0] != pred) return DM_EINVAL;
	int k = enc[1];
	if (k >= w * 8) return DM_EINVAL;
	memset(page, 0, DM_PAGE);
	bitr r = {.p = enc + 2, .n = n - 2};
	for (int j = 0; j < nw; j++) {
		if (!word_group_live(c->live, j * w, w)) continue;
		uint64_t z;
		int rc = rice_get(&r, k, L, B, &z);
		if (rc) return rc;
		uint64_t prev = prev_word(page, c, j * w, w);
		uint64_t cur = w == 4 ? (uint64_t) (prev + unzz32(z)) : prev + unzz64(z);
		uint8_t buf[8];
		if (w == 4)
			st32(buf, (uint32_t) cur);
		else
			st64(buf, cur);
		for (int b = 0; b < w; b++) {
			if (is_live(c->live, j * w + b)) page[j * w + b] = buf[b];
		}
	}
	size_t used = (br_pos(&r) + 7) / 8;
	if (used != n - 2) return DM_EINVAL;
	return DM_OK;
}

int dm_codec_decode(int pred, const uint8_t* enc, size_t n, const dm_codec_ctx* c, uint8_t* page) {
	if (!enc || !c || !page) return DM_EINVAL;
	if (pred == DM_P_RAW) {
		if (n != 4 + (size_t) DM_PAGE || enc[0] != DM_P_RAW) return DM_EINVAL;
		memcpy(page, enc + 4, DM_PAGE);
		for (int i = 0; i < DM_PAGE; i++) {
			if (!is_live(c->live, i)) page[i] = 0;
		}
		return DM_OK;
	}
	if (pred == DM_P_ZSTD1) {
		if (n <= 4 || enc[0] != DM_P_ZSTD1) return DM_EINVAL;
		if (!zdc && !(zdc = ZSTD_createDCtx())) return DM_ENOMEM;
		size_t d = ZSTD_decompressDCtx(zdc, page, DM_PAGE, enc + 4, n - 4);
		if (ZSTD_isError(d) || d != DM_PAGE) return DM_EINVAL;
		for (int i = 0; i < DM_PAGE; i++) {
			if (!is_live(c->live, i)) page[i] = 0;
		}
		return DM_OK;
	}
	if (pred == DM_P_ZERO || pred == DM_P_CONST || pred == DM_P_MODULE || pred == DM_P_TEMPORAL ||
		pred == DM_P_LUT || pred == DM_P_MATCH) {
		return decode_exact(pred, enc, n, c, page);
	}
	if (pred == DM_P_W32 || pred == DM_P_W64) return decode_word(pred, enc, n, c, page);
	return decode_rice8(pred, enc, n, c, page);
}

// #endregion
