#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "pools.h"
#include "util.h"
#include "zstd.h"

// #region restart layout

static uint64_t ld_le(const uint8_t* p, int w) {
	uint64_t v = 0;
	for (int j = 0; j < w; j++) v |= (uint64_t) p[j] << (8 * j);
	return v;
}

static uint64_t zigzag(uint64_t d, int w) {
	return ((d << 1) ^ (0 - (d >> (8 * w - 1)))) & dm_dsl_mask(w);
}

static uint64_t unzigzag(uint64_t z, int w) {
	return ((z >> 1) ^ (0 - (z & 1))) & dm_dsl_mask(w);
}

static int nblocks(int nel, int R) {
	return (nel + R - 1) / R;
}

// residuals of block b; tmp is a page of zeros that the call leaves as zeros
static void block_residuals(
	const dm_dsl* p, const dm_dsl_ctx* cc, const uint8_t* cur, int R, int b, uint8_t* tmp,
	uint64_t* zz
) {
	int w = p->w, nel = (int) DM_PAGE / w, e0 = b * R, e1 = e0 + R < nel ? e0 + R : nel;
	uint64_t m = dm_dsl_mask(w);
	memcpy(tmp + (size_t) e0 * w, cur + (size_t) e0 * w, (size_t) (e1 - e0) * w);
	for (int e = e0; e < e1; e++)
		zz[e - e0] =
			zigzag((ld_le(cur + (size_t) e * w, w) - dm_dsl_predict_elem(p, cc, tmp, e)) & m, w);
	memset(tmp + (size_t) e0 * w, 0, (size_t) (e1 - e0) * w);
}

static void restart_residuals(
	const dm_dsl* p, const dm_dsl_ctx* c, const uint8_t* cur, int R, uint64_t* zz
) {
	int nel = (int) DM_PAGE / p->w, nb = nblocks(nel, R);
	uint8_t tmp[DM_PAGE];
	uint64_t blk[DM_PAGE];
	dm_dsl_ctx cc = *c;
	cc.left = NULL;
	memset(tmp, 0, sizeof tmp);
	for (int b = 0; b < nb; b++) {
		block_residuals(p, &cc, cur, R, b, tmp, blk);
		int e0 = b * R, e1 = e0 + R < nel ? e0 + R : nel;
		memcpy(zz + e0, blk, (size_t) (e1 - e0) * sizeof *zz);
	}
}

static uint32_t code_len(uint64_t z, int k, int w) {
	uint64_t L = (uint64_t) dm_dsl_rice_L(w), q = z >> k;
	return q < L ? (uint32_t) (q + 1 + (uint64_t) k) : (uint32_t) (L + (uint64_t) (8 * w));
}

// bits before each block (cum[nb] is the total) under parameter k; 0 when an offset overflows 16
// bits
static int block_offsets(const uint64_t* zz, int nel, int w, int R, int k, uint32_t* cum) {
	int nb = nblocks(nel, R), ok = 1;
	uint32_t acc = 0;
	for (int b = 0; b < nb; b++) {
		cum[b] = acc;
		if (b && acc > 0xFFFF) ok = 0;
		for (int e = b * R; e < nel && e < (b + 1) * R; e++) acc += code_len(zz[e], k, w);
	}
	cum[nb] = acc;
	return ok;
}

int dm_pool_restart_bytes(const dm_dsl* p, const dm_dsl_ctx* c, const uint8_t* cur, int R) {
	if (!dm_dsl_valid(p) || R < 1) return DM_POOL_BIG;
	int w = p->w, nel = (int) DM_PAGE / w, k, nb = nblocks(nel, R);
	uint64_t zz[DM_PAGE];
	uint32_t cum[DM_PAGE + 1];
	restart_residuals(p, c, cur, R, zz);
	dm_dsl_rice_bits(zz, nel, w, &k);
	if (!block_offsets(zz, nel, w, R, k, cum)) return DM_POOL_BIG;
	return 2 + 2 * (nb - 1) + (int) ((cum[nb] + 7) / 8);
}

typedef struct bitw {
	uint8_t* p;
	size_t pos; // bits written
} bitw;

static void bw_put(bitw* w, int bit) {
	if ((w->pos & 7) == 0) w->p[w->pos >> 3] = 0;
	if (bit) w->p[w->pos >> 3] |= (uint8_t) (0x80 >> (w->pos & 7));
	w->pos++;
}

static void bw_bits(bitw* w, uint64_t v, int n) {
	for (int j = n - 1; j >= 0; j--) bw_put(w, (int) ((v >> j) & 1));
}

static void rice_put(bitw* w, uint64_t z, int k, int pw) {
	int L = dm_dsl_rice_L(pw), B = 8 * pw;
	uint64_t q = z >> k;
	if (q < (uint64_t) L) {
		for (uint64_t j = 0; j < q; j++) bw_put(w, 1);
		bw_put(w, 0);
		if (k) bw_bits(w, z & ((1ull << k) - 1), k);
	}
	else {
		for (int j = 0; j < L; j++) bw_put(w, 1);
		bw_bits(w, z, B);
	}
}

int dm_pool_restart_encode(
	const dm_dsl* p, const dm_dsl_ctx* c, const uint8_t* cur, int R, dm_buf* out
) {
	if (!dm_dsl_valid(p) || R < 1) return DM_EINVAL;
	int w = p->w, nel = (int) DM_PAGE / w, k, nb = nblocks(nel, R);
	uint64_t zz[DM_PAGE];
	uint32_t cum[DM_PAGE + 1];
	restart_residuals(p, c, cur, R, zz);
	dm_dsl_rice_bits(zz, nel, w, &k);
	if (!block_offsets(zz, nel, w, R, k, cum)) return DM_ELIMIT;
	size_t hdr = 2 + 2 * (size_t) (nb - 1), body = (cum[nb] + 7) / 8;
	uint8_t* buf = calloc(hdr + body + 1, 1);
	if (!buf) return DM_ENOMEM;
	buf[0] = 0;
	buf[1] = (uint8_t) k;
	for (int b = 1; b < nb; b++) {
		buf[2 + 2 * (b - 1)] = (uint8_t) cum[b];
		buf[3 + 2 * (b - 1)] = (uint8_t) (cum[b] >> 8);
	}
	bitw bw = {buf + hdr, 0};
	for (int e = 0; e < nel; e++) rice_put(&bw, zz[e], k, w);
	int rc = dm_buf_put(out, buf, hdr + body);
	free(buf);
	return rc;
}

typedef struct bitr {
	const uint8_t* p;
	size_t nbits, pos;
} bitr;

static int br_bit(bitr* r) {
	if (r->pos >= r->nbits) return -1;
	int b = (r->p[r->pos >> 3] >> (7 - (r->pos & 7))) & 1;
	r->pos++;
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

// decodes elements e0 .. last (inclusive) of one block into tmp (zeros elsewhere); r is at the
// block
static int decode_block(
	const dm_dsl* p, const dm_dsl_ctx* cc, bitr* r, int k, int e0, int last, uint8_t* tmp
) {
	int w = p->w, L = dm_dsl_rice_L(w), B = 8 * w;
	uint64_t m = dm_dsl_mask(w);
	for (int e = e0; e <= last; e++) {
		int q = 0;
		while (q < L) {
			int b = br_bit(r);
			if (b < 0) return DM_EINVAL;
			if (!b) break;
			q++;
		}
		uint64_t z, low = 0;
		if (q == L) {
			if (br_bits(r, B, &z)) return DM_EINVAL;
		}
		else {
			if (k && br_bits(r, k, &low)) return DM_EINVAL;
			z = ((uint64_t) q << k) | low;
		}
		uint64_t x = (dm_dsl_predict_elem(p, cc, tmp, e) + unzigzag(z, w)) & m;
		for (int j = 0; j < w; j++) tmp[(size_t) e * w + j] = (uint8_t) (x >> (8 * j));
	}
	return DM_OK;
}

static int open_stream(
	const dm_dsl* p, const uint8_t* enc, size_t n, int R, int* k, int* nb, size_t* hdr
) {
	if (!dm_dsl_valid(p) || R < 1 || !enc || n < 2) return DM_EINVAL;
	int nel = (int) DM_PAGE / p->w;
	*nb = nblocks(nel, R);
	*hdr = 2 + 2 * (size_t) (*nb - 1);
	*k = enc[1];
	if (n < *hdr || *k >= 8 * p->w) return DM_EINVAL;
	return DM_OK;
}

static size_t block_off(const uint8_t* enc, int b) {
	return b ? (size_t) enc[2 + 2 * (b - 1)] | (size_t) enc[3 + 2 * (b - 1)] << 8 : 0;
}

int dm_pool_restart_decode(
	const dm_dsl* p, const dm_dsl_ctx* c, const uint8_t* enc, size_t n, int R, uint8_t* page
) {
	int k, nb;
	size_t hdr;
	int rc = open_stream(p, enc, n, R, &k, &nb, &hdr);
	if (rc) return rc;
	int w = p->w, nel = (int) DM_PAGE / w;
	dm_dsl_ctx cc = *c;
	cc.left = NULL;
	uint8_t tmp[DM_PAGE];
	memset(page, 0, DM_PAGE);
	memset(tmp, 0, sizeof tmp);
	bitr r = {enc + hdr, (n - hdr) * 8, 0};
	for (int b = 0; b < nb; b++) {
		int e0 = b * R, e1 = e0 + R < nel ? e0 + R : nel;
		if (r.pos != block_off(enc, b)) return DM_EINVAL;
		if (b) memset(tmp + (size_t) (e0 - R) * w, 0, (size_t) R * w);
		rc = decode_block(p, &cc, &r, k, e0, e1 - 1, tmp);
		if (rc) return rc;
		memcpy(page + (size_t) e0 * w, tmp + (size_t) e0 * w, (size_t) (e1 - e0) * w);
	}
	return (r.pos + 7) / 8 == n - hdr ? DM_OK : DM_EINVAL;
}

int dm_pool_restart_get(
	const dm_dsl* p, const dm_dsl_ctx* c, const uint8_t* enc, size_t n, int R, int e, uint64_t* v
) {
	int k, nb;
	size_t hdr;
	int rc = open_stream(p, enc, n, R, &k, &nb, &hdr);
	if (rc) return rc;
	int w = p->w, nel = (int) DM_PAGE / w;
	if (e < 0 || e >= nel) return DM_EINVAL;
	int b = e / R;
	dm_dsl_ctx cc = *c;
	cc.left = NULL;
	uint8_t tmp[DM_PAGE];
	memset(tmp, 0, sizeof tmp);
	bitr r = {enc + hdr, (n - hdr) * 8, block_off(enc, b)};
	rc = decode_block(p, &cc, &r, k, b * R, e, tmp);
	if (rc) return rc;
	*v = ld_le(tmp + (size_t) e * w, w);
	return DM_OK;
}

int dm_pool_restart_block_bits(
	const dm_dsl* p, const dm_dsl_ctx* c, const uint8_t* cur, int R, int b, int k, uint32_t* bits
) {
	int nel = (int) DM_PAGE / p->w;
	if (!dm_dsl_valid(p) || R < 1 || b < 0 || b >= nblocks(nel, R) || k < 0 || k >= 8 * p->w)
		return DM_EINVAL;
	uint8_t tmp[DM_PAGE];
	uint64_t zz[DM_PAGE];
	dm_dsl_ctx cc = *c;
	cc.left = NULL;
	memset(tmp, 0, sizeof tmp);
	block_residuals(p, &cc, cur, R, b, tmp, zz);
	int n = (b + 1) * R < nel ? R : nel - b * R;
	uint32_t t = 0;
	for (int e = 0; e < n; e++) t += code_len(zz[e], k, p->w);
	*bits = t;
	return DM_OK;
}

int dm_pool_roundtrip(
	const dm_dsl* p, const dm_dsl_ctx* c, const uint8_t* cur, int R, uint64_t seed
) {
	dm_buf enc = {0};
	uint8_t page[DM_PAGE];
	int ok = dm_pool_restart_encode(p, c, cur, R, &enc) == DM_OK;
	ok = ok && dm_pool_restart_decode(p, c, enc.p, enc.n, R, page) == DM_OK &&
		 !memcmp(page, cur, DM_PAGE);
	dm_rng r;
	dm_rng_seed(&r, seed);
	int w = p->w, nel = (int) DM_PAGE / w;
	for (int i = 0; ok && i < 16; i++) {
		int e = (int) dm_rng_below(&r, (uint32_t) nel);
		uint64_t v;
		ok = dm_pool_restart_get(p, c, enc.p, enc.n, R, e, &v) == DM_OK &&
			 v == ld_le(cur + (size_t) e * w, w);
	}
	dm_buf_free(&enc);
	return ok;
}

// #endregion

// #region draw and statistics

static int cmp_u32_idx(const void* a, const void* b) {
	uint32_t x = *(const uint32_t*) a, y = *(const uint32_t*) b;
	return x < y ? -1 : x > y;
}

typedef struct fcnt {
	uint32_t count, i;
} fcnt;

static int cmp_fcnt(const void* a, const void* b) {
	const fcnt *x = a, *y = b;
	if (x->count != y->count) return x->count < y->count ? -1 : 1;
	return x->i < y->i ? -1 : x->i > y->i;
}

void dm_pool_waterfill(const uint32_t* count, size_t nfam, uint32_t total, uint32_t* quota) {
	if (!nfam) return;
	fcnt* o = malloc(nfam * sizeof *o);
	if (!o) {
		memset(quota, 0, nfam * sizeof *quota);
		return;
	}
	for (size_t i = 0; i < nfam; i++) o[i] = (fcnt){count[i], (uint32_t) i};
	qsort(o, nfam, sizeof *o, cmp_fcnt);
	uint64_t rem = total;
	for (size_t i = 0; i < nfam; i++) {
		uint64_t share = rem / (nfam - i);
		uint32_t q = (uint32_t) (o[i].count < share ? o[i].count : share);
		quota[o[i].i] = q;
		rem -= q;
	}
	// the integer division leaves a few units: one each to the families with spare samples,
	// smallest first
	for (int again = 1; rem && again;) {
		again = 0;
		for (size_t i = 0; i < nfam && rem; i++) {
			if (quota[o[i].i] < o[i].count) {
				quota[o[i].i]++;
				rem--;
				again = 1;
			}
		}
	}
	free(o);
}

typedef struct wkey {
	double key;
	uint32_t i;
} wkey;

static int cmp_wkey(const void* a, const void* b) {
	const wkey *x = a, *y = b;
	if (x->key != y->key) return x->key > y->key ? -1 : 1;
	return x->i < y->i ? -1 : x->i > y->i;
}

size_t dm_pool_draw(const float* w, size_t n, size_t k, uint64_t seed, uint32_t* out) {
	wkey* ks = malloc((n ? n : 1) * sizeof *ks);
	if (!ks) return 0;
	dm_rng r;
	dm_rng_seed(&r, seed ^ 0xAE5D4A17ull);
	size_t m = 0;
	for (size_t i = 0; i < n; i++) {
		if (!(w[i] > 0)) continue;
		double u = ((double) (dm_rng_next(&r) >> 11) + 0.5) / 9007199254740992.0;
		ks[m++] = (wkey){log(u) / (double) w[i], (uint32_t) i};
	}
	qsort(ks, m, sizeof *ks, cmp_wkey);
	if (k > m) k = m;
	for (size_t i = 0; i < k; i++) out[i] = ks[i].i;
	free(ks);
	return k;
}

static void ranks(const double* a, size_t n, double* r) {
	size_t* ix = malloc(n * sizeof *ix);
	if (!ix) return;
	for (size_t i = 0; i < n; i++) ix[i] = i;
	for (size_t i = 1; i < n; i++) {
		size_t t = ix[i], j = i;
		while (j && a[ix[j - 1]] > a[t]) {
			ix[j] = ix[j - 1];
			j--;
		}
		ix[j] = t;
	}
	for (size_t i = 0; i < n;) {
		size_t j = i;
		while (j + 1 < n && a[ix[j + 1]] == a[ix[i]]) j++;
		for (size_t q = i; q <= j; q++) r[ix[q]] = ((double) i + (double) j) / 2.0;
		i = j + 1;
	}
	free(ix);
}

double dm_pool_spearman(const double* a, const double* b, size_t n) {
	if (n < 2) return 0;
	double *ra = malloc(n * sizeof *ra), *rb = malloc(n * sizeof *rb);
	double c = 0;
	if (ra && rb) {
		ranks(a, n, ra);
		ranks(b, n, rb);
		double ma = 0, mb = 0;
		for (size_t i = 0; i < n; i++) ma += ra[i], mb += rb[i];
		ma /= (double) n, mb /= (double) n;
		double sab = 0, saa = 0, sbb = 0;
		for (size_t i = 0; i < n; i++) {
			sab += (ra[i] - ma) * (rb[i] - mb);
			saa += (ra[i] - ma) * (ra[i] - ma);
			sbb += (rb[i] - mb) * (rb[i] - mb);
		}
		c = saa > 0 && sbb > 0 ? sab / sqrt(saa * sbb) : 0;
	}
	free(ra);
	free(rb);
	return c;
}

// #endregion

// #region rules

static uint32_t distinct_families(uint32_t* f, size_t n) {
	qsort(f, n, sizeof *f, cmp_u32_idx);
	uint32_t d = 0;
	for (size_t i = 0; i < n; i++) d += i == 0 || f[i] != f[i - 1];
	return d;
}

int dm_pool_judge(const dm_pool_page* pg, size_t n, const dm_pool_rules* r, dm_pool_verdict* v) {
	memset(v, 0, sizeof *v);
	uint32_t* fam = malloc((n ? n : 1) * sizeof *fam);
	if (!fam) return DM_ENOMEM;
	size_t nw = 0;
	int64_t gain = 0;
	double wall = 0, inc_all = 0, new_all = 0, wwon = 0, inc_won = 0, new_won = 0;
	for (size_t i = 0; i < n; i++) {
		v->incumbent_bytes += pg[i].B;
		double wt = pg[i].weight;
		wall += wt;
		inc_all += wt * pg[i].t_inc;
		int won = pg[i].bytes_R < pg[i].B;
		new_all += wt * (won ? pg[i].t_new : pg[i].t_inc);
		if (!won) continue;
		gain += pg[i].B - pg[i].bytes_R;
		fam[nw++] = pg[i].family;
		v->won++;
		wwon += wt;
		inc_won += wt * pg[i].t_inc;
		new_won += wt * pg[i].t_new;
		if (!pg[i].trip_ok) v->trip_fail++;
		if (pg[i].t_new > pg[i].t_inc) v->slower_pairs++;
	}
	v->won_families = distinct_families(fam, nw);
	free(fam);
	v->net_bytes = gain - (int64_t) (r->program_bytes + DM_POOL_PER_PRED_B + DM_POOL_RESTART_B);
	if (r->kind == DM_POOL_ACCESS) {
		v->ns_inc = wall > 0 ? inc_all / wall : 0;
		v->ns_new = wall > 0 ? new_all / wall : 0;
		if (v->net_bytes <= 0) v->failed_mask |= 1u << 1;
		v->ns_saving = v->ns_inc > 0 ? 1.0 - v->ns_new / v->ns_inc : 0;
		if (v->ns_saving < DM_POOL_NS_SAVING) v->failed_mask |= 1u << 2;
	}
	else {
		v->ns_inc = wwon > 0 ? inc_won / wwon : 0;
		v->ns_new = wwon > 0 ? new_won / wwon : 0;
		v->ns_saving = v->ns_inc > 0 ? 1.0 - v->ns_new / v->ns_inc : 0;
		if (v->net_bytes <= 0 || (double) v->net_bytes < 0.05 * (double) v->incumbent_bytes)
			v->failed_mask |= 1u << 1;
		if (v->slower_pairs || !(v->ns_saving > 0)) v->failed_mask |= 1u << 2;
	}
	if (v->won < DM_POOL_MIN_WON || v->won_families < DM_POOL_MIN_FAMILIES)
		v->failed_mask |= 1u << 3;
	if (v->trip_fail) v->failed_mask |= 1u << 5;
	for (int c = 1; c <= 5; c++) {
		if (v->failed_mask & (1u << c)) {
			v->failed_clause = c;
			break;
		}
	}
	v->evaluable = r->n_promo_families >= (uint32_t) r->min_promo_families;
	v->promotable = v->evaluable && !v->failed_clause;
	if (!v->evaluable)
		snprintf(
			v->reason, sizeof v->reason, "n_promo_families %u below %d", r->n_promo_families,
			r->min_promo_families
		);
	else if (v->failed_clause)
		snprintf(v->reason, sizeof v->reason, "clause %d", v->failed_clause);
	else
		snprintf(v->reason, sizeof v->reason, "all clauses hold");
	return DM_OK;
}

static int cmp_page_family(const void* a, const void* b) {
	const dm_pool_page *x = *(const dm_pool_page* const*) a, *y = *(const dm_pool_page* const*) b;
	return x->family < y->family ? -1 : x->family > y->family;
}

int dm_pool_judge_release(
	const dm_pool_page* pg, size_t n, const dm_pool_rules* r, dm_pool_release* out
) {
	memset(out, 0, sizeof *out);
	const dm_pool_page** ix = malloc((n ? n : 1) * sizeof *ix);
	if (!ix) return DM_ENOMEM;
	for (size_t i = 0; i < n; i++) ix[i] = &pg[i];
	qsort(ix, n, sizeof *ix, cmp_page_family);
	for (size_t a = 0; a < n;) {
		size_t b = a;
		while (b < n && ix[b]->family == ix[a]->family) b++;
		out->families++;
		if (b - a >= DM_POOL_MIN_WON) {
			int64_t gain = 0;
			double inc = 0, nw = 0, w = 0, inc_won = 0, new_won = 0, w_won = 0;
			for (size_t i = a; i < b; i++) {
				const dm_pool_page* x = ix[i];
				int won = x->bytes_R < x->B;
				w += x->weight;
				inc += x->weight * x->t_inc;
				nw += x->weight * (won ? x->t_new : x->t_inc);
				if (!won) continue;
				gain += x->B - x->bytes_R;
				w_won += x->weight;
				inc_won += x->weight * x->t_inc;
				new_won += x->weight * x->t_new;
			}
			int64_t net = gain - (int64_t) r->program_bytes;
			int ns_ok = r->kind == DM_POOL_ACCESS ? nw < inc : new_won < inc_won;
			(void) w, (void) w_won;
			out->evaluated++;
			out->holding += net > 0 && ns_ok;
		}
		a = b;
	}
	free(ix);
	out->evaluable = out->families >= 2;
	out->holds = out->evaluated > 0 && out->holding == out->evaluated;
	return DM_OK;
}

// #endregion

// #region measurements on the CPU

static double now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double) ts.tv_sec * 1e9 + (double) ts.tv_nsec;
}

static int cmp_double(const void* a, const void* b) {
	double x = *(const double*) a, y = *(const double*) b;
	return x < y ? -1 : x > y;
}

static double median(double* v, size_t n) {
	if (!n) return 0;
	qsort(v, n, sizeof *v, cmp_double);
	return v[n / 2];
}

#define TIMED 256
#define RUNS 5

void dm_pool_zstd_ns(const dm_sample* s, size_t n, double* t_zstd) {
	double per[TIMED];
	size_t np = 0;
	uint8_t comp[ZSTD_COMPRESSBOUND(DM_PAGE)], out[DM_PAGE];
	for (int pass = 0; pass < 2 && !np; pass++) {
		for (size_t i = 0; i < n && np < TIMED; i++) {
			if (pass == 0 && s[i].best != DM_P_ZSTD1) continue;
			size_t z = ZSTD_compress(comp, sizeof comp, s[i].cur, DM_PAGE, 1);
			if (ZSTD_isError(z)) continue;
			double t[RUNS];
			for (int q = 0; q < RUNS; q++) {
				double t0 = now_ns();
				ZSTD_decompress(out, DM_PAGE, comp, z);
				t[q] = now_ns() - t0;
			}
			per[np++] = median(t, RUNS);
		}
	}
	*t_zstd = median(per, np);
}

static void sample_ctx(const dm_sample* s, dm_dsl_ctx* c) {
	dm_dsl_ctx_of(s, c);
	c->left = NULL;
}

int dm_pool_eval_access(
	const dm_dsl* p, const dm_sample* s, const float* wt, size_t n, int R, double t_zstd,
	dm_pool_page* pg, dm_pool_meas* m
) {
	double per[TIMED];
	size_t np = 0;
	memset(m, 0, sizeof *m);
	m->t_zstd = t_zstd;
	for (size_t i = 0; i < n; i++) {
		dm_dsl_ctx c;
		sample_ctx(&s[i], &c);
		pg[i] = (dm_pool_page){
			s[i].family,
			s[i].best_cost,
			dm_pool_restart_bytes(p, &c, s[i].cur, R),
			wt ? wt[i] : 1.0f,
			s[i].best == DM_P_ZSTD1 ? t_zstd : DM_POOL_NS_NATIVE,
			0,
			1
		};
		if (pg[i].bytes_R >= pg[i].B) continue;
		pg[i].trip_ok = (uint8_t) dm_pool_roundtrip(p, &c, s[i].cur, R, (uint64_t) i + 1);
		if (np < TIMED) {
			dm_buf enc = {0};
			if (dm_pool_restart_encode(p, &c, s[i].cur, R, &enc) == DM_OK) {
				int nel = (int) DM_PAGE / p->w, e = (R < nel ? R : nel) - 1;
				double t[RUNS];
				uint64_t v;
				for (int q = 0; q < RUNS; q++) {
					double t0 = now_ns();
					dm_pool_restart_get(p, &c, enc.p, enc.n, R, e, &v);
					t[q] = now_ns() - t0;
				}
				per[np++] = median(t, RUNS);
			}
			dm_buf_free(&enc);
		}
	}
	m->t_prog = median(per, np);
	m->timed = (uint32_t) np;
	for (size_t i = 0; i < n; i++) pg[i].t_new = m->t_prog;
	return DM_OK;
}

int dm_pool_touched_blocks(int w, int R, const uint8_t* cur, const uint8_t* parent) {
	int nel = (int) DM_PAGE / w, nb = nblocks(nel, R), cnt = 0;
	for (int b = 0; b < nb; b++) {
		int e1 = (b + 1) * R < nel ? (b + 1) * R : nel;
		size_t off = (size_t) b * R * w;
		if (memcmp(cur + off, parent + off, (size_t) (e1 - b * R) * w)) cnt++;
	}
	return cnt;
}

static double incumbent_update_ns(const dm_sample* s) {
	dm_codec_ctx cc;
	memset(&cc, 0, sizeof cc);
	cc.parent = s->has_parent ? s->parent : NULL;
	cc.module = s->has_module ? s->module : NULL;
	cc.left = s->page % 8 ? s->left : NULL;
	cc.lag_c = s->lag_c;
	cc.lag_s = s->lag_s;
	cc.page = s->page;
	double t[RUNS];
	dm_buf out = {0};
	int ok = s->best != DM_P_ZSTD1;
	for (int q = 0; q < RUNS && ok; q++) {
		out.n = 0;
		double t0 = now_ns();
		ok = dm_codec_encode(s->best, s->cur, &cc, &out) == DM_OK && out.n > 0;
		t[q] = now_ns() - t0;
	}
	dm_buf_free(&out);
	if (ok) return median(t, RUNS);
	uint8_t comp[ZSTD_COMPRESSBOUND(DM_PAGE)];
	for (int q = 0; q < RUNS; q++) {
		double t0 = now_ns();
		ZSTD_compress(comp, sizeof comp, s->cur, DM_PAGE, 1);
		t[q] = now_ns() - t0;
	}
	return median(t, RUNS);
}

int dm_pool_eval_mutation(
	const dm_dsl* p, const dm_sample* s, const float* wt, size_t n, int R, dm_pool_page* pg,
	dm_pool_meas* m
) {
	double per[TIMED];
	size_t np = 0;
	int* touched = malloc((n ? n : 1) * sizeof *touched);
	if (!touched) return DM_ENOMEM;
	memset(m, 0, sizeof *m);
	for (size_t i = 0; i < n; i++) {
		dm_dsl_ctx c;
		sample_ctx(&s[i], &c);
		pg[i] = (dm_pool_page){s[i].family,
							   s[i].best_cost,
							   dm_pool_restart_bytes(p, &c, s[i].cur, R),
							   wt ? wt[i] : 1.0f,
							   0,
							   0,
							   1};
		touched[i] = dm_pool_touched_blocks(p->w, R, s[i].cur, s[i].parent);
		if (pg[i].bytes_R >= pg[i].B) continue;
		pg[i].trip_ok = (uint8_t) dm_pool_roundtrip(p, &c, s[i].cur, R, (uint64_t) i + 1);
		pg[i].t_inc = incumbent_update_ns(&s[i]);
		if (np < TIMED) {
			uint64_t zz[DM_PAGE];
			int k, nel = (int) DM_PAGE / p->w;
			restart_residuals(p, &c, s[i].cur, R, zz);
			dm_dsl_rice_bits(zz, nel, p->w, &k);
			uint8_t buf[8 * DM_PAGE];
			double t[RUNS];
			for (int q = 0; q < RUNS; q++) {
				double t0 = now_ns();
				uint8_t tmp[DM_PAGE];
				uint64_t blk[DM_PAGE];
				memset(tmp, 0, sizeof tmp);
				dm_dsl_ctx cc = c;
				block_residuals(p, &cc, s[i].cur, R, 0, tmp, blk);
				bitw bw = {buf, 0};
				for (int e = 0; e < R && e < nel; e++) rice_put(&bw, blk[e], k, p->w);
				t[q] = now_ns() - t0;
			}
			per[np++] = median(t, RUNS);
		}
	}
	m->t_blockenc = median(per, np);
	m->timed = (uint32_t) np;
	for (size_t i = 0; i < n; i++) pg[i].t_new = touched[i] * m->t_blockenc;
	free(touched);
	return DM_OK;
}

double dm_pool_amplification(const dm_dsl* p, const dm_sample* s, size_t n) {
	uint64_t cb = 0, ce = 0;
	int nel = (int) DM_PAGE / p->w, w = p->w;
	uint64_t *za = malloc(DM_PAGE * sizeof *za), *zb = malloc(DM_PAGE * sizeof *zb);
	if (!za || !zb) {
		free(za);
		free(zb);
		return 0;
	}
	size_t used = 0;
	for (size_t i = 0; i < n && used < 128; i++) {
		int k = 0;
		for (int j = 0; j < (int) DM_PAGE; j++) k += s[i].cur[j] != s[i].parent[j];
		if (k < 1 || k > 16) continue;
		dm_dsl_ctx c;
		sample_ctx(&s[i], &c);
		dm_dsl_residuals(p, &c, s[i].cur, za);
		dm_dsl_residuals(p, &c, s[i].parent, zb);
		for (int e = 0; e < nel; e++) ce += za[e] != zb[e];
		cb += (uint64_t) k;
		used++;
		(void) w;
	}
	free(za);
	free(zb);
	return cb ? (double) ce / (double) cb : 0;
}

// #endregion
