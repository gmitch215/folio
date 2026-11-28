#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../vendor/cjson/cJSON.h"
#include "instr.h"
#include "m13.h"
#include "util.h"

// #region direct-access codec

#define NA (DM_PAGE + 4)
#define SPARSE_MAX 340
#define BITMAP_MAX 3032

static const char* const DA_NAME[DM_DA_N] = {"affine", "quad", "period", "xori"};

const char* dm_da_name(int kind) {
	return kind >= 0 && kind < DM_DA_N ? DA_NAME[kind] : "?";
}

static int live_at(const uint8_t* live, uint32_t i) {
	return !live || live[i];
}

static uint64_t wmask(int w) {
	return w >= 8 ? ~0ull : (1ull << (8 * w)) - 1;
}

static uint64_t ldw(const uint8_t* p, int w) {
	uint64_t v = 0;
	for (int s = 0; s < w; s++) v |= (uint64_t) p[s] << (8 * s);
	return v;
}

static int word_live(const uint8_t* live, int j, int w) {
	if (!live) return 1;
	for (int s = 0; s < w; s++)
		if (!live[j * w + s]) return 0;
	return 1;
}

// boyer-moore majority vote: the majority value when one exists, else some value; the exceptions
// are then counted exactly for whatever parameters the vote picked
typedef struct {
	uint64_t cand, cnt;
	int any;
} vote;

static void vote_add(vote* v, uint64_t x) {
	if (!v->cnt) {
		v->cand = x;
		v->cnt = 1;
	}
	else if (v->cand == x)
		v->cnt++;
	else
		v->cnt--;
	v->any = 1;
}

static uint64_t tri(uint64_t j) {
	return j * (j - 1) / 2;
}

static uint64_t word_at(const dm_da_plan* pl, uint64_t j) {
	switch (pl->kind) {
		case DM_DA_AFFINE: return pl->p[0] * j + pl->p[1];
		case DM_DA_QUAD: return pl->p[2] + pl->p[1] * j + pl->p[0] * (j ? tri(j) : 0);
		default: return j ^ pl->p[0];
	}
}

static uint8_t base_at(const dm_da_plan* pl, uint32_t i) {
	if (pl->kind == DM_DA_PERIOD) return pl->table[i % (uint32_t) pl->w];
	uint32_t w = (uint32_t) pl->w;
	return (uint8_t) (word_at(pl, i / w) >> (8 * (i % w)));
}

static void base_fill(const dm_da_plan* pl, uint8_t* out) {
	if (pl->kind == DM_DA_PERIOD) {
		for (uint32_t i = 0; i < DM_PAGE; i++) out[i] = pl->table[i % (uint32_t) pl->w];
		return;
	}
	int w = pl->w;
	for (int j = 0; j < DM_PAGE / w; j++) {
		uint64_t v = word_at(pl, (uint64_t) j);
		for (int s = 0; s < w; s++) out[j * w + s] = (uint8_t) (v >> (8 * s));
	}
}

static int param_bytes(const dm_da_plan* pl) {
	switch (pl->kind) {
		case DM_DA_AFFINE: return 2 * pl->w;
		case DM_DA_QUAD: return 3 * pl->w;
		case DM_DA_PERIOD: return pl->w;
		default: return pl->w;
	}
}

static int count_exc(const dm_da_plan* pl, const uint8_t* page, const uint8_t* live) {
	uint8_t b[DM_PAGE];
	base_fill(pl, b);
	int k = 0;
	for (uint32_t i = 0; i < DM_PAGE; i++) k += live_at(live, i) && page[i] != b[i];
	return k;
}

static void finish(dm_da_plan* pl, const uint8_t* page, const uint8_t* live) {
	pl->k = count_exc(pl, page, live);
	int tier = dm_codec_internal_exc_tier(pl->k);
	pl->cost = tier < 0 ? NA : 4 + param_bytes(pl) + tier;
	if (pl->cost > NA) pl->cost = NA;
}

static void fit_word(int kind, int w, const uint8_t* page, const uint8_t* live, dm_da_plan* pl) {
	memset(pl, 0, sizeof *pl);
	pl->kind = kind;
	pl->w = w;
	pl->cost = NA;
	uint64_t m = wmask(w);
	int n = DM_PAGE / w;
	uint64_t x[DM_PAGE];
	uint8_t lv[DM_PAGE];
	for (int j = 0; j < n; j++) {
		x[j] = ldw(page + j * w, w);
		lv[j] = (uint8_t) word_live(live, j, w);
	}
	if (kind == DM_DA_XORI) {
		vote c = {0};
		for (int j = 0; j < n; j++)
			if (lv[j]) vote_add(&c, (x[j] ^ (uint64_t) j) & m);
		pl->p[0] = c.any ? c.cand : 0;
	}
	else if (kind == DM_DA_AFFINE) {
		vote a = {0}, b = {0};
		for (int j = 0; j + 1 < n; j++)
			if (lv[j] && lv[j + 1]) vote_add(&a, (x[j + 1] - x[j]) & m);
		uint64_t av = a.any ? a.cand : 0;
		for (int j = 0; j < n; j++)
			if (lv[j]) vote_add(&b, (x[j] - av * (uint64_t) j) & m);
		pl->p[0] = av;
		pl->p[1] = b.any ? b.cand : 0;
	}
	else {
		vote a = {0}, b = {0}, c = {0};
		for (int j = 0; j + 2 < n; j++)
			if (lv[j] && lv[j + 1] && lv[j + 2]) vote_add(&a, (x[j + 2] - 2 * x[j + 1] + x[j]) & m);
		uint64_t av = a.any ? a.cand : 0;
		// a constant second difference of 0 is affine; leave it to DM_DA_AFFINE
		if (!av) return;
		for (int j = 0; j + 1 < n; j++)
			if (lv[j] && lv[j + 1]) vote_add(&b, (x[j + 1] - x[j] - av * (uint64_t) j) & m);
		uint64_t bv = b.any ? b.cand : 0;
		for (int j = 0; j < n; j++)
			if (lv[j])
				vote_add(&c, (x[j] - bv * (uint64_t) j - av * (j ? tri((uint64_t) j) : 0)) & m);
		pl->p[0] = av;
		pl->p[1] = bv;
		pl->p[2] = c.any ? c.cand : 0;
	}
	for (int i = 0; i < 3; i++) pl->p[i] &= m;
	finish(pl, page, live);
}

static void fit_period(int k, const uint8_t* page, const uint8_t* live, dm_da_plan* pl) {
	memset(pl, 0, sizeof *pl);
	pl->kind = DM_DA_PERIOD;
	pl->w = k;
	vote t[DM_DA_MAX_PERIOD];
	memset(t, 0, sizeof t);
	for (uint32_t i = 0; i < DM_PAGE; i++)
		if (live_at(live, i)) vote_add(&t[i % (uint32_t) k], page[i]);
	for (int r = 0; r < k; r++) pl->table[r] = t[r].any ? (uint8_t) t[r].cand : 0;
	finish(pl, page, live);
}

int dm_da_plan_page(int kind, const uint8_t* page, const uint8_t* live, dm_da_plan* pl) {
	if (!page || !pl || kind < 0 || kind >= DM_DA_N) return DM_EINVAL;
	memset(pl, 0, sizeof *pl);
	pl->kind = kind;
	pl->cost = NA;
	dm_da_plan t;
	if (kind == DM_DA_PERIOD) {
		// screen every period by how often a byte repeats at that lag, then fit the best three
		int score[DM_DA_MAX_PERIOD + 1] = {0};
		for (int k = 2; k <= DM_DA_MAX_PERIOD; k++) {
			int s = 0;
			for (uint32_t i = (uint32_t) k; i < DM_PAGE; i++)
				s += page[i] == page[i - (uint32_t) k] && live_at(live, i) &&
					 live_at(live, i - (uint32_t) k);
			score[k] = s;
		}
		int tried[DM_DA_MAX_PERIOD + 1] = {0};
		for (int round = 0; round < 3; round++) {
			int bk = 0;
			for (int k = 2; k <= DM_DA_MAX_PERIOD; k++)
				if (score[k] >= 0 && (!bk || score[k] > score[bk])) bk = k;
			if (!bk) break;
			score[bk] = -1;
			// a multiple of the true period scores as well as the period itself; its divisors are
			// tried too, and the smaller table wins on cost
			for (int d = 1; d <= bk / 2; d++) {
				int k = bk / d;
				if (bk % d || k < 2 || tried[k]) continue;
				tried[k] = 1;
				fit_period(k, page, live, &t);
				if (t.cost < pl->cost) *pl = t;
			}
		}
		return DM_OK;
	}
	static const int widths[4] = {1, 2, 4, 8};
	for (int wi = kind == DM_DA_XORI ? 1 : 0; wi < 4; wi++) {
		fit_word(kind, widths[wi], page, live, &t);
		if (t.cost < pl->cost) *pl = t;
	}
	return DM_OK;
}

// sparse: k u16 offsets then k values; bitmap: 512-byte presence map, 16 u16 exclusive superblock
// counts, k values; both padded to the tier (the exact-tier layout in codec.c)
static int put_exc(dm_buf* out, const uint16_t* offs, const uint8_t* vals, int k) {
	int tier = dm_codec_internal_exc_tier(k);
	if (tier < 0) return DM_EINVAL;
	size_t used;
	int r = DM_OK;
	if (k <= SPARSE_MAX) {
		for (int j = 0; !r && j < k; j++) {
			uint8_t o[2] = {(uint8_t) offs[j], (uint8_t) (offs[j] >> 8)};
			r = dm_buf_put(out, o, 2);
		}
		if (!r && k) r = dm_buf_put(out, vals, (size_t) k);
		used = 3 * (size_t) k;
	}
	else {
		uint8_t bm[512] = {0}, pb[32];
		uint16_t cnt[16] = {0}, run = 0;
		for (int j = 0; j < k; j++) {
			bm[offs[j] >> 3] |= (uint8_t) (1u << (offs[j] & 7));
			cnt[offs[j] >> 8]++;
		}
		for (int s = 0; s < 16; s++) {
			pb[2 * s] = (uint8_t) run;
			pb[2 * s + 1] = (uint8_t) (run >> 8);
			run = (uint16_t) (run + cnt[s]);
		}
		r = dm_buf_put(out, bm, 512);
		if (!r) r = dm_buf_put(out, pb, 32);
		if (!r) r = dm_buf_put(out, vals, (size_t) k);
		used = 544 + (size_t) k;
	}
	static const uint8_t zero[256];
	for (size_t pad = (size_t) tier - used; !r && pad;) {
		size_t c = pad < sizeof zero ? pad : sizeof zero;
		r = dm_buf_put(out, zero, c);
		pad -= c;
	}
	return r;
}

// 1 and *val when off is an exception, 0 when not, -1 when the payload is inconsistent
static int exc_find(const uint8_t* body, int k, uint32_t off, uint8_t* val) {
	if (k <= SPARSE_MAX) {
		int lo = 0, hi = k - 1;
		while (lo <= hi) {
			int mid = (lo + hi) / 2;
			uint32_t o = (uint32_t) (body[2 * mid] | body[2 * mid + 1] << 8);
			if (o == off) {
				*val = body[2 * k + mid];
				return 1;
			}
			if (o < off)
				lo = mid + 1;
			else
				hi = mid - 1;
		}
		return 0;
	}
	const uint8_t *bm = body, *pb = body + 512, *vals = body + 544;
	if (!((bm[off >> 3] >> (off & 7)) & 1)) return 0;
	uint32_t s = off >> 8;
	int rank = pb[2 * s] | pb[2 * s + 1] << 8;
	for (uint32_t b = s * 32; b < (off >> 3); b++) rank += __builtin_popcount(bm[b]);
	rank += __builtin_popcount(bm[off >> 3] & ((1u << (off & 7)) - 1));
	if (rank >= k) return -1;
	*val = vals[rank];
	return 1;
}

// the exception offsets of a payload, checked as codec.c checks them
static int exc_list(
	const uint8_t* body, int k, const uint8_t* live, uint16_t* eo, const uint8_t** vals
) {
	if (k <= SPARSE_MAX) {
		*vals = body + 2 * (size_t) k;
		int prev = -1;
		for (int j = 0; j < k; j++) {
			int o = body[2 * j] | body[2 * j + 1] << 8;
			if (o <= prev || o >= DM_PAGE || !live_at(live, (uint32_t) o)) return DM_EINVAL;
			eo[j] = (uint16_t) o;
			prev = o;
		}
		return DM_OK;
	}
	const uint8_t *bm = body, *pb = body + 512;
	*vals = body + 544;
	int cnt = 0;
	for (int i = 0; i < DM_PAGE; i++) {
		if (!((bm[i >> 3] >> (i & 7)) & 1)) continue;
		if (!live_at(live, (uint32_t) i) || cnt >= k) return DM_EINVAL;
		eo[cnt++] = (uint16_t) i;
	}
	if (cnt != k) return DM_EINVAL;
	int run = 0, idx = 0;
	for (int s = 0; s < 16; s++) {
		if ((pb[2 * s] | pb[2 * s + 1] << 8) != run) return DM_EINVAL;
		while (idx < k && eo[idx] < (s + 1) * 256) {
			idx++;
			run++;
		}
	}
	return DM_OK;
}

int dm_da_encode(const dm_da_plan* pl, const uint8_t* page, const uint8_t* live, dm_buf* out) {
	if (!pl || !page || !out || pl->cost >= NA) return DM_EINVAL;
	uint16_t offs[DM_PAGE];
	uint8_t vals[DM_PAGE], b[DM_PAGE];
	base_fill(pl, b);
	int k = 0;
	for (uint32_t i = 0; i < DM_PAGE; i++) {
		if (!live_at(live, i) || page[i] == b[i]) continue;
		offs[k] = (uint16_t) i;
		vals[k++] = page[i];
	}
	if (k != pl->k) return DM_EINVAL;
	uint8_t h[4] = {
		(uint8_t) (DM_DA_TAG | (unsigned) pl->kind), (uint8_t) pl->w, (uint8_t) k,
		(uint8_t) (k >> 8)
	};
	int r = dm_buf_put(out, h, 4);
	if (pl->kind == DM_DA_PERIOD) {
		if (!r) r = dm_buf_put(out, pl->table, (size_t) pl->w);
	}
	else {
		int np = pl->kind == DM_DA_QUAD ? 3 : pl->kind == DM_DA_AFFINE ? 2 : 1;
		for (int q = 0; !r && q < np; q++) {
			uint8_t pb[8];
			for (int s = 0; s < pl->w; s++) pb[s] = (uint8_t) (pl->p[q] >> (8 * s));
			r = dm_buf_put(out, pb, (size_t) pl->w);
		}
	}
	if (!r) r = put_exc(out, offs, vals, k);
	return r;
}

// parses the header and parameters; *body points at the exception payload
static int da_header(const uint8_t* enc, size_t n, dm_da_plan* pl, const uint8_t** body) {
	if (!enc || n < 4 || (enc[0] & 0xF0u) != DM_DA_TAG) return DM_EINVAL;
	memset(pl, 0, sizeof *pl);
	pl->kind = enc[0] & 0x0F;
	pl->w = enc[1];
	pl->k = enc[2] | enc[3] << 8;
	if (pl->kind >= DM_DA_N) return DM_EINVAL;
	if (pl->kind == DM_DA_PERIOD) {
		if (pl->w < 2 || pl->w > DM_DA_MAX_PERIOD) return DM_EINVAL;
	}
	else if (pl->w != 1 && pl->w != 2 && pl->w != 4 && pl->w != 8)
		return DM_EINVAL;
	if (pl->kind == DM_DA_XORI && pl->w == 1) return DM_EINVAL;
	int tier = dm_codec_internal_exc_tier(pl->k);
	if (tier < 0) return DM_EINVAL;
	size_t pbytes = (size_t) param_bytes(pl);
	if (n != 4 + pbytes + (size_t) tier) return DM_EINVAL;
	const uint8_t* p = enc + 4;
	if (pl->kind == DM_DA_PERIOD)
		memcpy(pl->table, p, (size_t) pl->w);
	else
		for (int q = 0; q < (int) (pbytes / (size_t) pl->w); q++)
			pl->p[q] = ldw(p + q * pl->w, pl->w);
	pl->cost = (int) n;
	*body = p + pbytes;
	return DM_OK;
}

int dm_da_decode(const uint8_t* enc, size_t n, const uint8_t* live, uint8_t* page) {
	dm_da_plan pl;
	const uint8_t* body;
	if (!page || da_header(enc, n, &pl, &body)) return DM_EINVAL;
	uint16_t eo[DM_PAGE];
	const uint8_t* vals;
	if (exc_list(body, pl.k, live, eo, &vals)) return DM_EINVAL;
	base_fill(&pl, page);
	if (live)
		for (int i = 0; i < DM_PAGE; i++)
			page[i] = (uint8_t) (page[i] & (uint8_t) (0 - (live[i] != 0)));
	for (int j = 0; j < pl.k; j++) page[eo[j]] = vals[j];
	return DM_OK;
}

int dm_da_get(const uint8_t* enc, size_t n, const uint8_t* live, uint32_t off, uint8_t* v) {
	dm_da_plan pl;
	const uint8_t* body;
	if (!v || off >= DM_PAGE || da_header(enc, n, &pl, &body)) return DM_EINVAL;
	if (!live_at(live, off)) {
		*v = 0;
		return DM_OK;
	}
	int f = exc_find(body, pl.k, off, v);
	if (f < 0) return DM_EINVAL;
	if (!f) *v = base_at(&pl, off);
	return DM_OK;
}

int dm_exact_get(
	int pred, const uint8_t* enc, size_t n, const dm_codec_ctx* c, uint32_t off, uint8_t* v
) {
	if (!enc || !c || !v || off >= DM_PAGE || n < 4 || enc[0] != pred) return DM_EINVAL;
	int dead = !live_at(c->live, off);
	if (pred == DM_P_ZERO) {
		if (n != 4) return DM_EINVAL;
		*v = 0;
		return DM_OK;
	}
	if (pred == DM_P_CONST) {
		if (n != 8) return DM_EINVAL;
		*v = dead ? 0 : enc[1];
		return DM_OK;
	}
	if (pred != DM_P_MODULE && pred != DM_P_TEMPORAL && pred != DM_P_LUT && pred != DM_P_MATCH)
		return DM_EINVAL;
	size_t hdr = pred == DM_P_MATCH ? 8 : 4;
	if (n < hdr) return DM_EINVAL;
	int k = enc[2] | enc[3] << 8;
	int tier = dm_codec_internal_exc_tier(k);
	if (tier < 0 || n != hdr + (size_t) tier) return DM_EINVAL;
	if (dead) {
		*v = 0;
		return DM_OK;
	}
	int f = exc_find(enc + hdr, k, off, v);
	if (f < 0) return DM_EINVAL;
	if (f) return DM_OK;
	uint8_t pb = c->parent ? c->parent[off] : 0;
	switch (pred) {
		case DM_P_MODULE: *v = c->module ? c->module[off] : 0; break;
		case DM_P_TEMPORAL: *v = pb; break;
		case DM_P_LUT: {
			if (!c->lut || c->lag_c < 1) return DM_EINVAL;
			uint64_t abs = (uint64_t) c->page * DM_PAGE + off;
			*v = c->lut[(abs % c->lag_c) * 256 + pb];
			break;
		}
		default: {
			uint32_t mo =
				(uint32_t) (enc[4] | enc[5] << 8 | enc[6] << 16 | (uint32_t) enc[7] << 24);
			int64_t j = (int64_t) c->page * DM_PAGE + off + (int32_t) mo;
			const uint8_t* pg = NULL;
			if (c->parent_mem && j >= 0 && j < (int64_t) c->parent_mem->size)
				pg = dm_mem_page(c->parent_mem, (uint32_t) (j / DM_PAGE));
			*v = pg ? pg[j % DM_PAGE] : 0;
		}
	}
	return DM_OK;
}

// #endregion

// #region sidecar

static uint64_t mix(uint64_t z) {
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	return z ^ (z >> 31);
}

// encode, decode and 16 gets against the page; 1 when all agree
static int verify_plan(
	const dm_da_plan* pl, const uint8_t* page, const uint8_t* live, uint64_t seed
) {
	dm_buf e = {0};
	uint8_t d[DM_PAGE];
	int ok = dm_da_encode(pl, page, live, &e) == DM_OK && e.n == (size_t) pl->cost &&
			 dm_da_decode(e.p, e.n, live, d) == DM_OK;
	for (uint32_t i = 0; ok && i < DM_PAGE; i++) ok = d[i] == (live_at(live, i) ? page[i] : 0);
	for (int t = 0; ok && t < 16; t++) {
		uint32_t off = (uint32_t) (mix(seed + (uint64_t) t) % DM_PAGE);
		uint8_t v;
		ok = dm_da_get(e.p, e.n, live, off, &v) == DM_OK && v == d[off];
	}
	dm_buf_free(&e);
	return ok;
}

int dm_m13_snapshot(
	const dm_mem* cur, const dm_alloc_map* live, const dm_row* rows, size_t rows_n,
	int verify_every, dm_m13_rec* recs, dm_m13_stats* st, dm_error* err
) {
	if (!cur || (!rows && rows_n) || (!recs && rows_n) || !st)
		return dm_err_set(err, DM_EINVAL, "m13: bad arguments");
	memset(st, 0, sizeof *st);
	int use_live = live && strcmp(live->family, "none") != 0;
	size_t rk = 0;
	uint8_t mask[DM_PAGE], zero[DM_PAGE];
	memset(zero, 0, sizeof zero);
	for (size_t r = 0; r < rows_n; r++) {
		const dm_row* row = &rows[r];
		dm_m13_rec* o = &recs[r];
		memset(o, 0, sizeof *o);
		o->page = row->page;
		for (int k = 0; k < DM_DA_N; k++) o->cost[k] = NA;
		st->pages++;
		if (row->page >= cur->npages || row->live == 0 || row->best == DM_P_ZERO ||
			row->best == DM_P_CONST)
			continue;
		const uint8_t* pg = dm_mem_page(cur, row->page);
		if (!pg) pg = zero;
		const uint8_t* lv = NULL;
		if (use_live) {
			uint64_t a0 = (uint64_t) row->page * DM_PAGE, a1 = a0 + DM_PAGE;
			memset(mask, 1, sizeof mask);
			// rows come in page order, so the range cursor only moves forward
			while (rk < live->nranges && live->ranges[rk][1] <= a0) rk++;
			for (size_t q = rk; q < live->nranges && live->ranges[q][0] < a1; q++) {
				uint64_t a = live->ranges[q][0] > a0 ? live->ranges[q][0] : a0;
				uint64_t b = live->ranges[q][1] < a1 ? live->ranges[q][1] : a1;
				if (a < b) memset(mask + (a - a0), 0, b - a);
			}
			lv = mask;
		}
		st->planned++;
		uint16_t base_best = NA;
		for (int p = 0; p < DM_NPRED; p++)
			if (row->cost[p] < base_best) base_best = row->cost[p];
		int best = -1;
		for (int k = 0; k < DM_DA_N; k++) {
			dm_da_plan pl;
			dm_da_plan_page(k, pg, lv, &pl);
			o->cost[k] = (uint16_t) pl.cost;
			o->w[k] = (uint8_t) pl.w;
			if (pl.cost < NA && (best < 0 || pl.cost < o->cost[best])) best = k;
			uint64_t seed = mix((uint64_t) row->snap_id << 32 ^ row->page ^ (uint64_t) k << 56);
			int win = pl.cost < base_best;
			if (pl.cost < NA &&
				(win || (verify_every > 0 && seed % (uint64_t) verify_every == 0))) {
				st->verified++;
				if (!verify_plan(&pl, pg, lv, seed)) st->verify_failures++;
			}
		}
		if (best >= 0) {
			st->best[best]++;
			if (o->cost[best] < base_best) st->wins++;
		}
	}
	return DM_OK;
}

// #endregion

// #region report

// access classes: implicit (zero, const, dead), self (module, direct-access predictors), ref (an
// exception list against the parent page), seq (a bitstream decoded in order; seql also reads the
// page before it), block (zstd), native (the page kept as is)
enum
{
	C_IMPL,
	C_SELF,
	C_REF,
	C_SEQ,
	C_SEQL,
	C_BLOCK,
	C_NATIVE,
	C_N
};
static const char* const CLS_NAME[C_N] = {"implicit", "self",  "ref",   "seq",
										  "seq_left", "block", "native"};

#define NCAND (DM_NPRED + DM_DA_N)

static int cand_cls(int c) {
	if (c >= DM_NPRED) return C_SELF;
	switch (c) {
		case DM_P_ZERO:
		case DM_P_CONST: return C_IMPL;
		case DM_P_MODULE: return C_SELF;
		case DM_P_RAW: return C_NATIVE;
		case DM_P_TEMPORAL:
		case DM_P_MATCH:
		case DM_P_LUT: return C_REF;
		case DM_P_TDELTA: return C_SEQ;
		case DM_P_ZSTD1: return C_BLOCK;
		default: return C_SEQL;
	}
}

static int needs_parent(int c) {
	return c == DM_P_TEMPORAL || c == DM_P_MATCH || c == DM_P_LUT || c == DM_P_TDELTA;
}

// policies: raw and zstd-1 baselines; per view (standalone without parent references, incremental
// with them) the oracle, the random-access-only oracle and random access or zstd; _base leaves the
// direct-access predictors out, so their share shows up as the difference
enum
{
	P_RAW,
	P_ZSTD,
	P_ORA_STD_BASE,
	P_ORA_STD,
	P_DIR_STD_BASE,
	P_DIR_STD,
	P_DOB_STD,
	P_ORA_INC_BASE,
	P_ORA_INC,
	P_DIR_INC_BASE,
	P_DIR_INC,
	P_DOB_INC,
	P_N
};
static const char* const POL_NAME[P_N] = {
	"raw",
	"zstd1",
	"oracle_std_base",
	"oracle_std",
	"direct_std_base",
	"direct_std",
	"direct_or_zstd_std",
	"oracle_inc_base",
	"oracle_inc",
	"direct_inc_base",
	"direct_inc",
	"direct_or_zstd_inc"
};

static int pol_inc(int p) {
	return p >= P_ORA_INC_BASE;
}

static int pol_allows(int p, int c) {
	if (p == P_RAW || p == P_ZSTD) return 0;
	if (!pol_inc(p) && needs_parent(c)) return 0;
	int base =
		p == P_ORA_STD_BASE || p == P_DIR_STD_BASE || p == P_ORA_INC_BASE || p == P_DIR_INC_BASE;
	if (base && c >= DM_NPRED) return 0;
	int cl = cand_cls(c);
	if (p == P_DIR_STD_BASE || p == P_DIR_STD || p == P_DIR_INC_BASE || p == P_DIR_INC)
		return cl == C_IMPL || cl == C_SELF || cl == C_REF;
	if (p == P_DOB_STD || p == P_DOB_INC) return cl != C_SEQ && cl != C_SEQL;
	return 1;
}

enum
{
	V_LIVE,
	V_Q3,
	V_ADAPT,
	V_INIT,
	V_VALID,
	V_N
};
static const char* const VIEW_NAME[V_N] = {
	"live", "live_q3_corpus", "live_adapters", "instantiate", "validation"
};
static const char* const VIEW_POP[V_N] = {
	"every corpus and adapter snapshot in keep/rows, test split excluded",
	"corpus snapshots (ladders 0-3) with q >= 3 from the stats lines, test split excluded",
	"adapter snapshots (ladder 5) with q >= 3 from the stats lines, test split excluded; adapters "
	"reach q 4 or q 2 only",
	"keep/init-rows, the instantiate images, test split excluded",
	"keep/rows-validation, the validation group (production adapter runs and imported chains)"
};

typedef struct {
	uint32_t family;
	double pages, logical;
	double cost[P_N], amp[P_N], mat[P_N];
	double cls[P_N][C_N]; // logical bytes per class
} facc;

typedef struct {
	facc* f;
	size_t n, cap;
	uint32_t* keys; // open addressing, family + 1, 0 empty
	int32_t* slot;
	size_t hcap;
	// da wins against the base standalone oracle: pages and bytes saved per kind
	double da_win_pages[DM_DA_N], da_win_saved[DM_DA_N];
	double da_pages; // pages with a sidecar record
	uint64_t width_wins[DM_DA_N][65];
	// incremental reference chains (oracle_inc and direct_inc)
	uint64_t depth_hist[2][9]; // 1..8, 8+ in the last bucket; index 0 unused
	uint64_t ref_unknown[2], ref_on_mat[2];
	// mutation: pages whose parent page was direct standalone
	uint64_t mut_parent_direct, mut_unchanged, mut_still_direct, mut_changed_still_direct;
	uint64_t snaps, rows, sidecar_rows, sidecar_mismatch, no_stats;
} vacc;

static facc* fam_get(vacc* v, uint32_t family) {
	if (v->n * 2 >= v->hcap) {
		size_t nc = v->hcap ? v->hcap * 2 : 1024;
		uint32_t* nk = calloc(nc, sizeof *nk);
		int32_t* ns = calloc(nc, sizeof *ns);
		if (!nk || !ns) {
			free(nk);
			free(ns);
			return NULL;
		}
		for (size_t i = 0; i < v->hcap; i++) {
			if (!v->keys[i]) continue;
			size_t h = (v->keys[i] * 2654435761u) & (nc - 1);
			while (nk[h]) h = (h + 1) & (nc - 1);
			nk[h] = v->keys[i];
			ns[h] = v->slot[i];
		}
		free(v->keys);
		free(v->slot);
		v->keys = nk;
		v->slot = ns;
		v->hcap = nc;
	}
	uint32_t key = family + 1;
	size_t h = (key * 2654435761u) & (v->hcap - 1);
	while (v->keys[h] && v->keys[h] != key) h = (h + 1) & (v->hcap - 1);
	if (v->keys[h]) return &v->f[v->slot[h]];
	if (v->n == v->cap) {
		size_t nc = v->cap ? v->cap * 2 : 256;
		facc* nf = realloc(v->f, nc * sizeof *nf);
		if (!nf) return NULL;
		v->f = nf;
		v->cap = nc;
	}
	memset(&v->f[v->n], 0, sizeof v->f[v->n]);
	v->f[v->n].family = family;
	v->keys[h] = key;
	v->slot[h] = (int32_t) v->n;
	return &v->f[v->n++];
}

// per-snapshot page states kept for children: class and reference depth under oracle_inc and
// direct_inc, and the class under direct_std; freed when the last child is read
typedef struct {
	uint64_t snap;
	uint32_t npages;
	uint8_t* st; // 3 bytes per page: (cls | depth << 3) for P_ORA_INC, P_DIR_INC; cls for P_DIR_STD
	int children;
} pstate;

typedef struct {
	uint64_t snap;
	int8_t q;
	uint8_t adapter; // ladder 5
	uint64_t parent;
	int children;
} sinfo;

typedef struct {
	sinfo* s;
	size_t n, cap;
	pstate* ps;
	size_t np, pcap;
	double dec_ns[DM_NPRED], dec_w[DM_NPRED];
	uint64_t stats_lines, stats_bad;
} ctx13;

static int cmp_sinfo(const void* a, const void* b) {
	uint64_t x = ((const sinfo*) a)->snap, y = ((const sinfo*) b)->snap;
	return x < y ? -1 : x > y;
}

static sinfo* sinfo_find(ctx13* c, uint64_t snap) {
	size_t lo = 0, hi = c->n;
	while (lo < hi) {
		size_t mid = (lo + hi) / 2;
		if (c->s[mid].snap < snap)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo < c->n && c->s[lo].snap == snap ? &c->s[lo] : NULL;
}

static void load_stats13(ctx13* c, const char* path) {
	FILE* fp = fopen(path, "r");
	if (!fp) return;
	char* line = NULL;
	size_t cap = 0;
	while (getline(&line, &cap, fp) > 0) {
		c->stats_lines++;
		cJSON* j = cJSON_Parse(line);
		cJSON* snap = j ? cJSON_GetObjectItemCaseSensitive(j, "snap") : NULL;
		cJSON* q = j ? cJSON_GetObjectItemCaseSensitive(j, "q") : NULL;
		cJSON* par = j ? cJSON_GetObjectItemCaseSensitive(j, "parent") : NULL;
		cJSON* med = j ? cJSON_GetObjectItemCaseSensitive(j, "decode_ns_median") : NULL;
		cJSON* pages = j ? cJSON_GetObjectItemCaseSensitive(
							   cJSON_GetObjectItemCaseSensitive(j, "stats"), "live_pages"
						   )
						 : NULL;
		if (!cJSON_IsNumber(snap) || snap->valuedouble < 0) {
			c->stats_bad++;
			cJSON_Delete(j);
			continue;
		}
		if (c->n == c->cap) {
			size_t nc = c->cap ? c->cap * 2 : 4096;
			sinfo* ns = realloc(c->s, nc * sizeof *ns);
			if (!ns) {
				cJSON_Delete(j);
				break;
			}
			c->s = ns;
			c->cap = nc;
		}
		sinfo* si = &c->s[c->n++];
		si->snap = (uint64_t) snap->valuedouble;
		si->q = cJSON_IsNumber(q) && q->valuedouble >= 0 && q->valuedouble <= 5
					? (int8_t) q->valueint
					: -1;
		si->parent = cJSON_IsNumber(par) && par->valuedouble > 0 ? (uint64_t) par->valuedouble : 0;
		cJSON* ld = cJSON_GetObjectItemCaseSensitive(j, "ladder");
		si->adapter = cJSON_IsNumber(ld) && ld->valueint == 5;
		si->children = 0;
		// decode ns per predictor, weighted by live pages, for the latency model
		double w = cJSON_IsNumber(pages) ? pages->valuedouble : 0;
		if (cJSON_IsArray(med) && cJSON_GetArraySize(med) == DM_NPRED && w > 0) {
			for (int p = 0; p < DM_NPRED; p++) {
				double ns = cJSON_GetArrayItem(med, p)->valuedouble;
				if (ns > 0) {
					c->dec_ns[p] += ns * w;
					c->dec_w[p] += w;
				}
			}
		}
		cJSON_Delete(j);
	}
	free(line);
	fclose(fp);
	if (c->n) qsort(c->s, c->n, sizeof *c->s, cmp_sinfo);
	for (size_t i = 0; i < c->n; i++) {
		sinfo* p = c->s[i].parent ? sinfo_find(c, c->s[i].parent) : NULL;
		if (p) p->children++;
	}
}

static pstate* pstate_find(ctx13* c, uint64_t snap) {
	for (size_t i = 0; i < c->np; i++)
		if (c->ps[i].snap == snap) return &c->ps[i];
	return NULL;
}

static void pstate_drop(ctx13* c, pstate* p) {
	free(p->st);
	*p = c->ps[--c->np];
}

static uint64_t name_id(const char* name, const char* suffix, int* ok) {
	char* end;
	unsigned long long v = strtoull(name, &end, 10);
	*ok = end != name && !strcmp(end, suffix);
	return v;
}

static int cmp_u64(const void* a, const void* b) {
	uint64_t x = *(const uint64_t*) a, y = *(const uint64_t*) b;
	return x < y ? -1 : x > y;
}

// numeric ids of the <id><suffix> files in dir, ascending (parents before children)
static int list_ids(const char* dir, const char* suffix, uint64_t** out, size_t* n) {
	*out = NULL;
	*n = 0;
	DIR* d = opendir(dir);
	if (!d) return DM_OK;
	size_t cap = 0;
	struct dirent* e;
	while ((e = readdir(d))) {
		int ok;
		uint64_t id = name_id(e->d_name, suffix, &ok);
		if (!ok) continue;
		if (*n == cap) {
			size_t nc = cap ? cap * 2 : 1024;
			uint64_t* t = realloc(*out, nc * sizeof *t);
			if (!t) {
				closedir(d);
				return DM_ENOMEM;
			}
			*out = t;
			cap = nc;
		}
		(*out)[(*n)++] = id;
	}
	closedir(d);
	if (*n) qsort(*out, *n, sizeof **out, cmp_u64);
	return DM_OK;
}

// a whole rows or sidecar file; NULL when missing, short or another layout
static void* read_records(
	const char* path, const char* magic, uint32_t version, size_t rec, size_t* count,
	uint32_t* extra
) {
	dm_buf b = {0};
	if (dm_read_file(path, &b, (size_t) 1 << 31, NULL) != DM_OK) return NULL;
	uint32_t w[4];
	void* out = NULL;
	if (b.n >= 24 && !memcmp(b.p, magic, 8)) {
		memcpy(w, b.p + 8, sizeof w);
		int okv = version ? w[0] == version : (w[0] == 0x31574f52u && w[1] == DM_SCHEMA);
		uint32_t rsz = version ? w[1] : w[2];
		uint32_t cnt = version ? w[2] : w[3];
		size_t have = (b.n - 24) / rec;
		if (okv && rsz == rec && cnt <= have) {
			*count = cnt ? cnt : have;
			if (extra) *extra = version ? w[3] : 0;
			out = malloc(*count * rec + 1);
			if (out) memcpy(out, b.p + 24, *count * rec);
		}
	}
	dm_buf_free(&b);
	return out;
}

typedef struct {
	int cand, cls;
	double cost;
} pick;

static pick choose(int p, const uint16_t* c, int have_da) {
	pick best = {DM_P_RAW, C_NATIVE, NA};
	if (p == P_RAW) return (pick){DM_P_RAW, C_NATIVE, DM_PAGE};
	if (p == P_ZSTD) {
		if (c[DM_P_ZSTD1] < NA) best = (pick){DM_P_ZSTD1, C_BLOCK, c[DM_P_ZSTD1]};
		return best;
	}
	for (int k = 0; k < NCAND; k++) {
		if (k >= DM_NPRED && !have_da) break;
		if (k == DM_P_RAW || !pol_allows(p, k) || c[k] >= NA) continue;
		if (c[k] < best.cost) best = (pick){k, cand_cls(k), c[k]};
	}
	return best;
}

typedef struct {
	int prev_page;
	double dprev[P_N]; // bytes to materialize for the last byte of the previous page
} chainst;

// the pick of policy p for one page and the bytes a uniformly random read of it materializes; seq
// pages decode from the start (half a page on average) and seql pages also need the last byte of
// the page before, which costs that page's own chain unless it is random access
static pick pol_page(
	int p, const uint16_t* cost, int have_da, int live, int contiguous, chainst* ch, double* amp
) {
	pick pk = choose(p, cost, have_da);
	if (!live && p != P_RAW) pk = (pick){DM_P_ZERO, C_IMPL, 4};
	double dself = 0, dleft = contiguous ? ch->dprev[p] : 0;
	*amp = 0;
	switch (pk.cls) {
		case C_BLOCK:
			*amp = DM_PAGE;
			dself = DM_PAGE;
			break;
		case C_SEQ:
			*amp = DM_PAGE / 2.0;
			dself = DM_PAGE;
			break;
		case C_SEQL:
			*amp = DM_PAGE / 2.0 + dleft;
			dself = DM_PAGE + dleft;
			break;
		default: break;
	}
	ch->dprev[p] = dself;
	return pk;
}

static void view_rows(
	vacc* v, ctx13* c, const dm_row* rows, size_t n, const dm_m13_rec* side, size_t side_n,
	uint64_t snap, uint64_t parent, int track
) {
	pstate* par = parent ? pstate_find(c, parent) : NULL;
	pstate mine = {snap, 0, NULL, 0};
	if (track) {
		uint32_t mx = 0;
		for (size_t i = 0; i < n; i++)
			if (rows[i].page + 1 > mx) mx = rows[i].page + 1;
		mine.npages = mx;
		mine.st = calloc((size_t) mx * 3 + 1, 1);
		if (!mine.st) track = 0;
	}
	int have_da = side && side_n == n;
	if (side && !have_da) v->sidecar_mismatch++;
	chainst ch = {-2, {0}};
	int counted = 0;
	for (size_t i = 0; i < n; i++) {
		const dm_row* r = &rows[i];
		if (r->split == 2) continue;
		if (!counted) v->snaps++, counted = 1;
		v->rows++;
		facc* f = fam_get(v, r->family);
		if (!f) return;
		uint16_t cost[NCAND];
		for (int k = 0; k < DM_NPRED; k++) cost[k] = r->cost[k] > NA ? NA : r->cost[k];
		cost[DM_P_RAW] = NA;
		int da = have_da && side[i].page == r->page;
		if (have_da && !da) v->sidecar_mismatch++;
		for (int k = 0; k < DM_DA_N; k++) cost[DM_NPRED + k] = da ? side[i].cost[k] : NA;
		if (da) {
			v->sidecar_rows++;
			v->da_pages++;
		}
		int contiguous = (int) r->page == ch.prev_page + 1 && !(r->flags & DM_ROW_KEYFRAME);
		f->pages++;
		f->logical += DM_PAGE;
		uint8_t pst[3] = {0, 0, 0};
		for (int p = 0; p < P_N; p++) {
			double amp;
			pick pk = pol_page(p, cost, da, r->live != 0, contiguous, &ch, &amp);
			f->cost[p] += pk.cost;
			f->amp[p] += amp;
			f->mat[p] += amp > 0;
			f->cls[p][pk.cls] += DM_PAGE;
			if (p == P_ORA_INC || p == P_DIR_INC) {
				int t = p == P_DIR_INC;
				int depth = 0;
				if (pk.cls == C_REF) {
					if (!parent)
						depth = 1; // the parent is the instantiate image, read from the module
					else if (par && r->page < par->npages) {
						uint8_t ps = par->st[(size_t) r->page * 3 + (size_t) t];
						int pc = ps & 7, pd = ps >> 3;
						depth = pd + 1;
						if (pc == C_SEQ || pc == C_SEQL || pc == C_BLOCK) v->ref_on_mat[t]++;
					}
					else
						v->ref_unknown[t]++;
					if (depth) v->depth_hist[t][depth > 8 ? 8 : depth]++;
				}
				pst[t] = (uint8_t) (pk.cls | (depth > 31 ? 31 : depth) << 3);
			}
			if (p == P_DIR_STD) pst[2] = (uint8_t) pk.cls;
		}
		if (da) {
			double base = choose(P_ORA_STD_BASE, cost, 0).cost;
			pick pk = choose(P_ORA_STD, cost, 1);
			if (pk.cand >= DM_NPRED && pk.cost < base) {
				int k = pk.cand - DM_NPRED;
				v->da_win_pages[k]++;
				v->da_win_saved[k] += base - pk.cost;
				int w = side[i].w[k];
				v->width_wins[k][w > 64 ? 64 : w]++;
			}
		}
		if (par && r->page < par->npages && r->live) {
			uint8_t pc = par->st[(size_t) r->page * 3 + 2];
			if (pc == C_IMPL || pc == C_SELF) {
				v->mut_parent_direct++;
				int still = pst[2] == C_IMPL || pst[2] == C_SELF;
				if (r->changed == 0) v->mut_unchanged++;
				v->mut_still_direct += still;
				if (r->changed != 0 && r->changed != 0xFFFF) v->mut_changed_still_direct += still;
			}
		}
		if (track && r->page < mine.npages) memcpy(mine.st + (size_t) r->page * 3, pst, 3);
		ch.prev_page = (int) r->page;
	}
	if (par && --par->children <= 0) pstate_drop(c, par);
	if (track) {
		sinfo* si = sinfo_find(c, snap);
		mine.children = si ? si->children : 0;
		if (mine.children <= 0)
			free(mine.st);
		else {
			if (c->np == c->pcap) {
				size_t nc = c->pcap ? c->pcap * 2 : 64;
				pstate* t = realloc(c->ps, nc * sizeof *t);
				if (!t) {
					free(mine.st);
					return;
				}
				c->ps = t;
				c->pcap = nc;
			}
			c->ps[c->np++] = mine;
		}
	}
}

static uint64_t rnd13(uint64_t* s) {
	return mix(*s += 0x9e3779b97f4a7c15ull);
}

// family-weighted expansion (mean over families of logical / retained) with a percentile bootstrap
static void fam_ratio(const vacc* v, int p, double* mean, double* lo, double* hi) {
	*mean = *lo = *hi = NAN;
	if (!v->n) return;
	double *r = malloc(v->n * sizeof *r), *bs = malloc(1000 * sizeof *bs);
	if (!r || !bs) {
		free(r);
		free(bs);
		return;
	}
	double s = 0;
	for (size_t i = 0; i < v->n; i++) {
		r[i] = v->f[i].cost[p] > 0 ? v->f[i].logical / v->f[i].cost[p] : 0;
		s += r[i];
	}
	*mean = s / (double) v->n;
	uint64_t seed = 13;
	for (int b = 0; b < 1000; b++) {
		double t = 0;
		for (size_t i = 0; i < v->n; i++) t += r[rnd13(&seed) % v->n];
		bs[b] = t / (double) v->n;
	}
	for (int i = 1; i < 1000; i++) {
		double x = bs[i];
		int j = i - 1;
		while (j >= 0 && bs[j] > x) {
			bs[j + 1] = bs[j];
			j--;
		}
		bs[j + 1] = x;
	}
	*lo = bs[25];
	*hi = bs[974];
	free(r);
	free(bs);
}

static double rnz(double x) {
	return isfinite(x) ? round(x * 1000.0) / 1000.0 : 0;
}

// median ns of one random byte read for each representation; background measurements, as M11
typedef struct {
	double raw, da0, da_sparse, da_bitmap, exact_sparse, exact_bitmap;
} bench13;

static double bench_one(const uint8_t* enc, size_t n, int pred, const dm_codec_ctx* cx, int da) {
	double med[5];
	uint64_t seed = 99;
	volatile uint8_t sink = 0;
	for (int rep = 0; rep < 5; rep++) {
		double t0 = dm_mono();
		for (int i = 0; i < 20000; i++) {
			uint32_t off = (uint32_t) (rnd13(&seed) % DM_PAGE);
			uint8_t v = 0;
			if (da)
				dm_da_get(enc, n, NULL, off, &v);
			else if (pred >= 0)
				dm_exact_get(pred, enc, n, cx, off, &v);
			else
				v = enc[off];
			sink ^= v;
		}
		med[rep] = (dm_mono() - t0) * 1e9 / 20000.0;
	}
	(void) sink;
	for (int i = 1; i < 5; i++)
		for (int j = i; j > 0 && med[j - 1] > med[j]; j--) {
			double t = med[j];
			med[j] = med[j - 1];
			med[j - 1] = t;
		}
	return med[2];
}

static void run_bench(bench13* b) {
	uint8_t page[DM_PAGE], mod[DM_PAGE];
	uint64_t s = 7;
	for (int j = 0; j < DM_PAGE / 4; j++) {
		uint32_t v = 1000u + 7u * (uint32_t) j;
		memcpy(page + 4 * j, &v, 4);
	}
	b->raw = bench_one(page, DM_PAGE, -1, NULL, 0);
	static const int ks[3] = {0, 300, 2000};
	double* slot[3] = {&b->da0, &b->da_sparse, &b->da_bitmap};
	for (int t = 0; t < 3; t++) {
		uint8_t pg[DM_PAGE];
		memcpy(pg, page, DM_PAGE);
		for (int e = 0; e < ks[t]; e++) pg[(e * 2) % DM_PAGE] ^= 0x5A;
		dm_da_plan pl;
		dm_da_plan_page(DM_DA_AFFINE, pg, NULL, &pl);
		dm_buf enc = {0};
		*slot[t] = pl.cost < NA && dm_da_encode(&pl, pg, NULL, &enc) == DM_OK
					   ? bench_one(enc.p, enc.n, 0, NULL, 1)
					   : NAN;
		dm_buf_free(&enc);
	}
	for (int i = 0; i < DM_PAGE; i++) mod[i] = (uint8_t) rnd13(&s);
	static const int ke[2] = {300, 2000};
	double* es[2] = {&b->exact_sparse, &b->exact_bitmap};
	for (int t = 0; t < 2; t++) {
		uint8_t pg[DM_PAGE];
		memcpy(pg, mod, DM_PAGE);
		for (int e = 0; e < ke[t]; e++) pg[(e * 2) % DM_PAGE] ^= 0x5A;
		dm_codec_ctx cx = {0};
		cx.module = mod;
		dm_buf enc = {0};
		*es[t] = dm_codec_encode(DM_P_MODULE, pg, &cx, &enc) == DM_OK
					 ? bench_one(enc.p, enc.n, DM_P_MODULE, &cx, 0)
					 : NAN;
		dm_buf_free(&enc);
	}
}

static void put_view(cJSON* o, const vacc* v, const ctx13* c, const bench13* b) {
	cJSON_AddNumberToObject(o, "snapshots", (double) v->snaps);
	cJSON_AddNumberToObject(o, "snapshots_without_stats", (double) v->no_stats);
	cJSON_AddNumberToObject(o, "rows", (double) v->rows);
	cJSON_AddNumberToObject(o, "families", (double) v->n);
	cJSON_AddNumberToObject(o, "rows_with_sidecar", (double) v->sidecar_rows);
	cJSON_AddNumberToObject(o, "sidecar_mismatches", (double) v->sidecar_mismatch);
	double tot_log = 0, tot[P_N] = {0}, amp[P_N] = {0}, mat[P_N] = {0}, cls[P_N][C_N];
	memset(cls, 0, sizeof cls);
	for (size_t i = 0; i < v->n; i++) {
		tot_log += v->f[i].logical;
		for (int p = 0; p < P_N; p++) {
			tot[p] += v->f[i].cost[p];
			amp[p] += v->f[i].amp[p];
			mat[p] += v->f[i].mat[p];
			for (int k = 0; k < C_N; k++) cls[p][k] += v->f[i].cls[p][k];
		}
	}
	double pages = tot_log / DM_PAGE;
	double dns[DM_NPRED];
	for (int p = 0; p < DM_NPRED; p++) dns[p] = c->dec_w[p] > 0 ? c->dec_ns[p] / c->dec_w[p] : NAN;
	cJSON* pol = cJSON_AddObjectToObject(o, "policies");
	double fr[P_N], fa[P_N];
	for (int p = 0; p < P_N; p++) {
		cJSON* x = cJSON_AddObjectToObject(pol, POL_NAME[p]);
		double mean, lo, hi;
		fam_ratio(v, p, &mean, &lo, &hi);
		fr[p] = tot[p] > 0 ? tot_log / tot[p] : 0;
		fa[p] = pages > 0 ? amp[p] / pages : 0;
		cJSON_AddNumberToObject(x, "expansion_bytes", rnz(fr[p]));
		cJSON_AddNumberToObject(x, "expansion_family", rnz(mean));
		cJSON_AddNumberToObject(x, "expansion_family_lo", rnz(lo));
		cJSON_AddNumberToObject(x, "expansion_family_hi", rnz(hi));
		cJSON_AddNumberToObject(x, "retained_bytes", tot[p]);
		cJSON_AddNumberToObject(x, "materialized_bytes_per_read", rnz(fa[p]));
		cJSON_AddNumberToObject(
			x, "pages_needing_materialization", rnz(pages > 0 ? mat[p] / pages : 0)
		);
		cJSON* cs = cJSON_AddObjectToObject(x, "logical_share_by_class");
		for (int k = 0; k < C_N; k++)
			cJSON_AddNumberToObject(cs, CLS_NAME[k], rnz(tot_log > 0 ? cls[p][k] / tot_log : 0));
		// latency model: measured gets for random-access classes, measured full decodes scaled by
		// the bytes a read materializes for the rest
		double self_ns = b->da_sparse, ref_ns = b->exact_sparse;
		double ns = ((cls[p][C_IMPL] + cls[p][C_NATIVE]) / DM_PAGE) * b->raw +
					(cls[p][C_SELF] / DM_PAGE) * self_ns + (cls[p][C_REF] / DM_PAGE) * ref_ns;
		double seq_ns = isfinite(dns[DM_P_W32]) ? dns[DM_P_W32] : NAN;
		double blk_ns = dns[DM_P_ZSTD1];
		double seq_pages = (cls[p][C_SEQ] + cls[p][C_SEQL]) / DM_PAGE,
			   blk_pages = cls[p][C_BLOCK] / DM_PAGE;
		double seq_amp = amp[p] - blk_pages * DM_PAGE;
		ns += (seq_amp > 0 ? seq_amp / DM_PAGE : 0) * seq_ns + blk_pages * blk_ns;
		(void) seq_pages;
		cJSON_AddNumberToObject(x, "modeled_ns_per_read", pages > 0 ? rnz(ns / pages) : 0);
	}
	cJSON* fr_arr = cJSON_AddArrayToObject(o, "pareto_expansion_vs_materialization");
	for (int p = 0; p < P_N; p++) {
		int dominated = 0;
		for (int q = 0; q < P_N && !dominated; q++)
			dominated =
				q != p && fr[q] >= fr[p] && fa[q] <= fa[p] && (fr[q] > fr[p] || fa[q] < fa[p]);
		if (!dominated) cJSON_AddItemToArray(fr_arr, cJSON_CreateString(POL_NAME[p]));
	}
	cJSON* da = cJSON_AddObjectToObject(o, "direct_access_predictors");
	cJSON_AddNumberToObject(da, "pages_planned", v->da_pages);
	for (int k = 0; k < DM_DA_N; k++) {
		cJSON* x = cJSON_AddObjectToObject(da, dm_da_name(k));
		cJSON_AddNumberToObject(x, "wins_over_base_std", v->da_win_pages[k]);
		cJSON_AddNumberToObject(x, "bytes_saved", v->da_win_saved[k]);
		int bw = 0;
		for (int w = 1; w <= 64; w++)
			if (v->width_wins[k][w] > v->width_wins[k][bw]) bw = w;
		cJSON_AddNumberToObject(
			x, k == DM_DA_PERIOD ? "most_common_period" : "most_common_width", bw
		);
	}
	// a snapshot missing from snap_stats has no known parent, so depth and mutation read as 1 and 0
	int blind = v->no_stats > 0 && v->no_stats >= v->snaps;
	if (blind) {
		cJSON_AddStringToObject(
			o, "reference_depth",
			"not measured: no snapshot of this view is in keep/snap_stats.jsonl"
		);
		cJSON_AddStringToObject(
			o, "mutation_of_direct_pages",
			"not measured: no snapshot of this view is in keep/snap_stats.jsonl"
		);
		return;
	}
	cJSON* dep = cJSON_AddObjectToObject(o, "reference_depth");
	for (int t = 0; t < 2; t++) {
		cJSON* x = cJSON_AddObjectToObject(dep, t ? "direct_inc" : "oracle_inc");
		cJSON* h = cJSON_AddArrayToObject(x, "depth_1_to_8plus");
		for (int d = 1; d <= 8; d++)
			cJSON_AddItemToArray(h, cJSON_CreateNumber((double) v->depth_hist[t][d]));
		cJSON_AddNumberToObject(x, "unknown_parent", (double) v->ref_unknown[t]);
		cJSON_AddNumberToObject(x, "reference_page_materialized", (double) v->ref_on_mat[t]);
	}
	cJSON* mu = cJSON_AddObjectToObject(o, "mutation_of_direct_pages");
	cJSON_AddNumberToObject(mu, "parent_page_direct_std", (double) v->mut_parent_direct);
	cJSON_AddNumberToObject(mu, "unchanged", (double) v->mut_unchanged);
	cJSON_AddNumberToObject(mu, "still_direct_std", (double) v->mut_still_direct);
	cJSON_AddNumberToObject(
		mu, "changed_and_still_direct_std", (double) v->mut_changed_still_direct
	);
}

static int run_view(
	vacc* v, ctx13* c, const char* keep, const char* sub, int view, int track, dm_error* err
) {
	char dir[1024], sdir[1024];
	snprintf(dir, sizeof dir, "%s/%s", keep, sub);
	snprintf(sdir, sizeof sdir, "%s/m13/%s", keep, sub);
	uint64_t* ids;
	size_t n;
	if (list_ids(dir, ".bin", &ids, &n))
		return dm_err_set(err, DM_ENOMEM, "m13: out of memory listing %s", dir);
	for (size_t i = 0; i < n; i++) {
		sinfo* si = sinfo_find(c, ids[i]);
		if (view == V_Q3 && (!si || si->q < 3 || si->adapter)) continue;
		if (view == V_ADAPT && (!si || si->q < 3 || !si->adapter)) continue;
		char p[1100];
		snprintf(p, sizeof p, "%s/%llu.bin", dir, (unsigned long long) ids[i]);
		size_t rn = 0, sn = 0;
		uint32_t base_n = 0;
		dm_row* rows = read_records(p, "DMROWS01", 0, sizeof(dm_row), &rn, NULL);
		if (!rows) continue;
		snprintf(p, sizeof p, "%s/%llu.bin", sdir, (unsigned long long) ids[i]);
		dm_m13_rec* side =
			read_records(p, "DMM13R01", DM_M13_VERSION, sizeof(dm_m13_rec), &sn, &base_n);
		if (side && base_n != rn) {
			free(side);
			side = NULL;
			v->sidecar_mismatch++;
		}
		if (!si) v->no_stats++;
		view_rows(v, c, rows, rn, side, sn, ids[i], si ? si->parent : 0, track);
		free(rows);
		free(side);
	}
	free(ids);
	// a parent state left over had a child outside this view; release them all
	while (c->np) pstate_drop(c, &c->ps[c->np - 1]);
	return DM_OK;
}

// known-answer lab: pages generated from planted direct-access functions with 0, 20 and 205 byte
// exceptions, and adversarial pages (noise, PRNG output, an affine page with 60% of its words
// replaced). A planted page is recovered when the planner returns the planted kind, width and
// parameters with no more exceptions than planted, better when it finds something no costlier, else
// failed. Noise and PRNG pages should leave every kind unusable; the 60% page may keep a usable
// plan from its intact words. The majority vote needs most word pairs intact, so heavy noise at
// wide words is where recall drops; the lab measures that rather than assuming it away. Reported
// apart from real figures
typedef struct {
	int kind, w;
} labcase;

static const labcase LAB13[] = {{DM_DA_AFFINE, 1},  {DM_DA_AFFINE, 2},  {DM_DA_AFFINE, 4},
								{DM_DA_AFFINE, 8},  {DM_DA_QUAD, 2},    {DM_DA_QUAD, 4},
								{DM_DA_QUAD, 8},    {DM_DA_PERIOD, 2},  {DM_DA_PERIOD, 3},
								{DM_DA_PERIOD, 5},  {DM_DA_PERIOD, 12}, {DM_DA_PERIOD, 24},
								{DM_DA_PERIOD, 64}, {DM_DA_XORI, 2},    {DM_DA_XORI, 4},
								{DM_DA_XORI, 8}};
#define NLAB13 (sizeof LAB13 / sizeof LAB13[0])
static const int LAB_NOISE[3] = {0, 20, 205};

static void lab_page(const labcase* lc, uint64_t* seed, dm_da_plan* pl, uint8_t* pg) {
	memset(pl, 0, sizeof *pl);
	pl->kind = lc->kind;
	pl->w = lc->w;
	uint64_t m = wmask(lc->w);
	if (lc->kind == DM_DA_PERIOD)
		for (int r = 0; r < lc->w; r++) pl->table[r] = (uint8_t) rnd13(seed);
	else {
		for (int q = 0; q < 3; q++) pl->p[q] = rnd13(seed) & m;
		if (lc->kind == DM_DA_QUAD && !pl->p[0]) pl->p[0] = 1;
		if (lc->kind == DM_DA_AFFINE && !pl->p[0]) pl->p[0] = 3;
		if (lc->kind != DM_DA_QUAD) pl->p[2] = 0;
		if (lc->kind == DM_DA_XORI) pl->p[1] = 0;
	}
	base_fill(pl, pg);
}

static int same_params(const dm_da_plan* a, const dm_da_plan* b) {
	if (a->kind != b->kind || a->w != b->w) return 0;
	if (a->kind == DM_DA_PERIOD) return !memcmp(a->table, b->table, (size_t) a->w);
	return a->p[0] == b->p[0] && a->p[1] == b->p[1] && a->p[2] == b->p[2];
}

static void put_lab(cJSON* root) {
	cJSON* o = cJSON_AddObjectToObject(root, "lab");
	cJSON_AddNumberToObject(o, "pages_per_case", 32);
	cJSON* cs = cJSON_AddArrayToObject(o, "planted");
	uint64_t seed = 0x13;
	for (size_t c = 0; c < NLAB13; c++) {
		for (int nz = 0; nz < 3; nz++) {
			int rec = 0, bet = 0, fail = 0;
			for (int t = 0; t < 32; t++) {
				dm_da_plan truth, got;
				uint8_t pg[DM_PAGE];
				lab_page(&LAB13[c], &seed, &truth, pg);
				for (int e = 0; e < LAB_NOISE[nz]; e++) {
					uint32_t at = (uint32_t) (rnd13(&seed) % DM_PAGE);
					pg[at] = (uint8_t) (pg[at] ^ (1 + rnd13(&seed) % 255));
				}
				// the true exception count (two flips can land on one byte)
				truth.k = count_exc(&truth, pg, NULL);
				int tier = dm_codec_internal_exc_tier(truth.k);
				int tcost = tier < 0 ? NA : 4 + param_bytes(&truth) + tier;
				dm_da_plan_page(LAB13[c].kind, pg, NULL, &got);
				if (same_params(&got, &truth) && got.k <= truth.k)
					rec++;
				else if (got.cost <= tcost && got.cost < NA)
					bet++;
				else
					fail++;
			}
			cJSON* x = cJSON_CreateObject();
			cJSON_AddStringToObject(x, "kind", dm_da_name(LAB13[c].kind));
			cJSON_AddNumberToObject(
				x, LAB13[c].kind == DM_DA_PERIOD ? "period" : "width", LAB13[c].w
			);
			cJSON_AddNumberToObject(x, "noise_bytes", LAB_NOISE[nz]);
			cJSON_AddNumberToObject(x, "recovered", rec);
			cJSON_AddNumberToObject(x, "better", bet);
			cJSON_AddNumberToObject(x, "failed", fail);
			cJSON_AddItemToArray(cs, x);
		}
	}
	static const char* const ADV[3] = {"noise", "prng", "affine_60pct_replaced"};
	cJSON* ad = cJSON_AddArrayToObject(o, "adversarial");
	for (int a = 0; a < 3; a++) {
		int usable = 0;
		for (int t = 0; t < 32; t++) {
			uint8_t pg[DM_PAGE];
			if (a == 0)
				for (int i = 0; i < DM_PAGE; i++) pg[i] = (uint8_t) rnd13(&seed);
			else if (a == 1) {
				uint64_t x = rnd13(&seed) | 1;
				for (int j = 0; j < DM_PAGE / 8; j++) {
					x = x * 6364136223846793005ull + 1442695040888963407ull;
					uint64_t v = x >> 11;
					memcpy(pg + 8 * j, &v, 8);
				}
			}
			else {
				dm_da_plan truth;
				labcase lc = {DM_DA_AFFINE, 4};
				lab_page(&lc, &seed, &truth, pg);
				for (int j = 0; j < DM_PAGE / 4; j++)
					if (rnd13(&seed) % 100 < 60) {
						uint32_t v = (uint32_t) rnd13(&seed);
						memcpy(pg + 4 * j, &v, 4);
					}
			}
			int any = 0;
			for (int k = 0; k < DM_DA_N; k++) {
				dm_da_plan got;
				dm_da_plan_page(k, pg, NULL, &got);
				any |= got.cost < NA;
			}
			usable += any;
		}
		cJSON* x = cJSON_CreateObject();
		cJSON_AddStringToObject(x, "case", ADV[a]);
		cJSON_AddNumberToObject(x, "pages", 32);
		cJSON_AddNumberToObject(x, "usable_plans", usable);
		cJSON_AddItemToArray(ad, x);
	}
}

// family-weighted figures over the access profiles in keep/m13/profile: one number per family (the
// mean over its profiled binaries), then the mean, median, min and max over families
#define PF_N 15
static const char* const PF_NAME[PF_N] = {
	"touched_share",
	"hot_p99_share",
	"reads_per_write",
	"access_on_direct_oracle",
	"access_on_materialized_oracle",
	"access_on_native_direct",
	"read_bytes_materialized_oracle",
	"read_bytes_materialized_direct_or_zstd",
	"expansion_oracle_std",
	"expansion_touched_native",
	"expansion_touched_materialized_native",
	"expansion_written_or_materialized_native",
	"expansion_touched_direct",
	"site_p99_share",
	"touched_direct_over_touched_native"
};

static double jget(const cJSON* o, const char* a, const char* b) {
	const cJSON* x = cJSON_GetObjectItemCaseSensitive(o, a);
	if (b) x = cJSON_GetObjectItemCaseSensitive(x, b);
	return cJSON_IsNumber(x) ? x->valuedouble : NAN;
}

// the summary of each workload's simulation (derived m13 simulate), keyed by workload id
static void put_simulation(cJSON* root, const char* keep) {
	char dir[1024];
	snprintf(dir, sizeof dir, "%s/m13/sim", keep);
	uint64_t* ids;
	size_t n;
	cJSON* o = cJSON_AddObjectToObject(root, "simulation");
	if (list_ids(dir, ".json", &ids, &n)) {
		free(ids);
		return;
	}
	for (size_t i = 0; i < n; i++) {
		char p[1100], key[32];
		snprintf(p, sizeof p, "%s/%llu.json", dir, (unsigned long long) ids[i]);
		snprintf(key, sizeof key, "%llu", (unsigned long long) ids[i]);
		dm_buf b = {0};
		if (dm_read_file(p, &b, 1 << 22, NULL) != DM_OK) continue;
		cJSON* j = b.p ? cJSON_ParseWithLength((const char*) b.p, b.n) : NULL;
		dm_buf_free(&b);
		const cJSON* s = j ? cJSON_GetObjectItemCaseSensitive(j, "summary") : NULL;
		if (s) cJSON_AddItemToObject(o, key, cJSON_Duplicate(s, 1));
		cJSON_Delete(j);
	}
	free(ids);
}

typedef struct pfrow {
	uint32_t fam;
	char wfam[64]; // an adapter workload's family name; empty in a corpus profile or an older file
	int adapter;   // input "adapt:<adapter>/<size>"
	double v[PF_N];
} pfrow;

static int cmp_dbl(const void* a, const void* b) {
	double x = *(const double*) a, y = *(const double*) b;
	return x < y ? -1 : x > y;
}

typedef struct fpt {
	char key[96];
	cJSON* proto; // policy, direct, write_native, frame_fraction of the first row seen
	double *exp, *ov, *ou;
	size_t n, cap;
} fpt;

static double median_of(double* v, size_t n) {
	if (!n) return NAN;
	qsort(v, n, sizeof *v, cmp_dbl);
	return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

// item 6: capacity against execution cost over the simulated policies, one row per workload, the
// median per policy; a point is on the frontier when no other point has more expansion at no more
// overhead. Both overhead bounds are kept (simulator version 2)
static void put_frontier(cJSON* root, const char* keep) {
	char dir[1024];
	snprintf(dir, sizeof dir, "%s/m13/sim", keep);
	uint64_t* ids;
	size_t n;
	cJSON* o = cJSON_AddObjectToObject(root, "frontier");
	cJSON_AddStringToObject(
		o, "weighting", "workload: the median over simulated workloads, each once"
	);
	if (list_ids(dir, ".json", &ids, &n)) {
		free(ids);
		cJSON_AddNumberToObject(o, "workloads", 0);
		return;
	}
	fpt pts[128];
	size_t np = 0, used = 0;
	for (size_t i = 0; i < n; i++) {
		char p[1100];
		snprintf(p, sizeof p, "%s/%llu.json", dir, (unsigned long long) ids[i]);
		dm_buf b = {0};
		if (dm_read_file(p, &b, 1 << 22, NULL) != DM_OK) continue;
		cJSON* j = b.p ? cJSON_ParseWithLength((const char*) b.p, b.n) : NULL;
		dm_buf_free(&b);
		const cJSON* v = cJSON_GetObjectItemCaseSensitive(j, "version");
		if (!cJSON_IsNumber(v) || v->valueint < 2) {
			cJSON_Delete(j);
			continue;
		}
		used++;
		const cJSON* r;
		cJSON_ArrayForEach(r, cJSON_GetObjectItemCaseSensitive(j, "policies")) {
			const char* pol = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(r, "policy"));
			const char* fr =
				cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(r, "frame_fraction"));
			double ex = jget(r, "expansion", NULL), ov = jget(r, "overhead", NULL);
			double ou = jget(r, "overhead_upper", NULL);
			if (!pol || !fr || !isfinite(ex) || !isfinite(ov) || !isfinite(ou)) continue;
			char key[96];
			snprintf(
				key, sizeof key, "%s|%d|%d|%s", pol,
				cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "direct")),
				cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "write_native")), fr
			);
			size_t k = 0;
			while (k < np && strcmp(pts[k].key, key)) k++;
			if (k == np) {
				if (np == sizeof pts / sizeof pts[0]) continue;
				memset(&pts[k], 0, sizeof pts[k]);
				snprintf(pts[k].key, sizeof pts[k].key, "%s", key);
				pts[k].proto = cJSON_CreateObject();
				cJSON_AddStringToObject(pts[k].proto, "policy", pol);
				cJSON_AddBoolToObject(
					pts[k].proto, "direct",
					cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "direct"))
				);
				cJSON_AddBoolToObject(
					pts[k].proto, "write_native",
					cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "write_native"))
				);
				cJSON_AddStringToObject(pts[k].proto, "frame_fraction", fr);
				np++;
			}
			fpt* f = &pts[k];
			if (f->n == f->cap) {
				size_t nc = f->cap ? 2 * f->cap : 64;
				double* a = realloc(f->exp, nc * sizeof *a);
				double* c = a ? realloc(f->ov, nc * sizeof *c) : NULL;
				double* d = c ? realloc(f->ou, nc * sizeof *d) : NULL;
				if (a) f->exp = a;
				if (c) f->ov = c;
				if (d) f->ou = d;
				if (!a || !c || !d) continue;
				f->cap = nc;
			}
			f->exp[f->n] = ex, f->ov[f->n] = ov, f->ou[f->n] = ou;
			f->n++;
		}
		cJSON_Delete(j);
	}
	free(ids);
	cJSON_AddNumberToObject(o, "workloads", (double) used);
	double me[128], mo[128], mu[128];
	for (size_t k = 0; k < np; k++) {
		me[k] = median_of(pts[k].exp, pts[k].n);
		mo[k] = median_of(pts[k].ov, pts[k].n);
		mu[k] = median_of(pts[k].ou, pts[k].n);
	}
	cJSON* arr = cJSON_AddArrayToObject(o, "points");
	for (size_t k = 0; k < np; k++) {
		int pl = 1, pu = 1;
		for (size_t q = 0; q < np; q++) {
			if (q == k) continue;
			if (me[q] >= me[k] && mo[q] <= mo[k] && (me[q] > me[k] || mo[q] < mo[k])) pl = 0;
			if (me[q] >= me[k] && mu[q] <= mu[k] && (me[q] > me[k] || mu[q] < mu[k])) pu = 0;
		}
		cJSON* x = pts[k].proto;
		cJSON_AddNumberToObject(x, "workloads", (double) pts[k].n);
		cJSON_AddNumberToObject(x, "expansion_median", me[k]);
		cJSON_AddNumberToObject(x, "overhead_median", mo[k]);
		cJSON_AddNumberToObject(x, "overhead_upper_median", mu[k]);
		cJSON_AddBoolToObject(x, "frontier", pl);
		cJSON_AddBoolToObject(x, "frontier_upper", pu);
		cJSON_AddItemToArray(arr, x);
		free(pts[k].exp), free(pts[k].ov), free(pts[k].ou);
	}
}

static int pf_read(const char* path, pfrow* r) {
	dm_buf b = {0};
	if (dm_read_file(path, &b, 1 << 22, NULL) != DM_OK) return -1;
	cJSON* j = b.p ? cJSON_ParseWithLength((const char*) b.p, b.n) : NULL;
	dm_buf_free(&b);
	if (!j) return -1;
	double pages = jget(j, "pages", NULL), R = jget(j, "reads", NULL), W = jget(j, "writes", NULL);
	double* v = r->v;
	v[0] = pages > 0 ? jget(j, "pages_touched", NULL) / pages : NAN;
	v[1] = pages > 0 ? jget(j, "hot_pages", "p99") / pages : NAN;
	v[2] = W > 0 ? R / W : NAN;
	const cJSON* cls = cJSON_GetObjectItemCaseSensitive(j, "access_share_by_class");
	const cJSON* ac = cJSON_GetObjectItemCaseSensitive(cls, "oracle_std");
	v[3] = jget(ac, "implicit", NULL) + jget(ac, "self", NULL) + jget(ac, "ref", NULL);
	v[4] = jget(ac, "seq", NULL) + jget(ac, "seq_left", NULL) + jget(ac, "block", NULL);
	v[5] = jget(cls, "direct_std", "native");
	v[6] = jget(j, "materialized_bytes_per_read_weighted", "oracle_std");
	v[7] = jget(j, "materialized_bytes_per_read_weighted", "direct_or_zstd_std");
	v[8] = jget(j, "expansion", "oracle_std");
	v[9] = jget(j, "expansion", "touched_native");
	v[10] = jget(j, "expansion", "touched_materialized_native");
	v[11] = jget(j, "expansion", "written_or_materialized_native");
	v[12] = jget(j, "expansion", "touched_direct");
	double sites = jget(j, "sites", "instrumented");
	v[13] = sites > 0 ? jget(j, "sites", "p99") / sites : NAN;
	v[14] = v[9] > 0 ? v[12] / v[9] : NAN;
	r->fam = (uint32_t) jget(j, "family", NULL);
	const char* wf = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "wfamily"));
	snprintf(r->wfam, sizeof r->wfam, "%s", wf ? wf : "");
	const cJSON* in = cJSON_GetObjectItemCaseSensitive(j, "input");
	r->adapter = cJSON_IsString(in) && !strncmp(in->valuestring, "adapt:", 6);
	cJSON_Delete(j);
	return 0;
}

// the family unit of a profile: the workload family when it is an adapter profile that names one
// and the summary is by workload family, else the binary family
static void pf_key(const pfrow* r, int by_wf, char key[80]) {
	if (by_wf && r->adapter && r->wfam[0])
		snprintf(key, 80, "w:%s", r->wfam);
	else
		snprintf(key, 80, "b:%u", r->fam);
}

// want: -1 every profile, 0 corpus runs, 1 adapter workloads. The adapter summary counts workload
// families; the others count binary families
static void pf_summary(cJSON* o, const pfrow* r, size_t n, int want) {
	int by_wf = want == 1;
	char (*keys)[80] = malloc((n ? n : 1) * sizeof *keys);
	char (*fam)[80] = malloc((n ? n : 1) * sizeof *fam);
	double* x = malloc((n ? n : 1) * sizeof *x);
	size_t nb = 0, nf = 0, nowf = 0;
	for (size_t i = 0; keys && fam && i < n; i++) {
		if (want >= 0 && r[i].adapter != want) continue;
		pf_key(&r[i], by_wf, keys[i]);
		nb++;
		nowf += by_wf && !r[i].wfam[0];
		size_t k = 0;
		while (k < nf && strcmp(fam[k], keys[i])) k++;
		if (k == nf) memcpy(fam[nf++], keys[i], sizeof fam[0]);
	}
	cJSON_AddNumberToObject(o, "profiles", (double) nb);
	cJSON_AddNumberToObject(o, "families", (double) nf);
	cJSON_AddStringToObject(o, "family_unit", by_wf ? "workload family" : "binary family");
	if (by_wf) cJSON_AddNumberToObject(o, "profiles_without_workload_family", (double) nowf);
	cJSON* m = cJSON_AddObjectToObject(o, "family_weighted");
	for (int q = 0; keys && fam && x && q < PF_N; q++) {
		size_t c = 0;
		for (size_t k = 0; k < nf; k++) {
			double s = 0;
			size_t cnt = 0;
			for (size_t i = 0; i < n; i++) {
				if ((want >= 0 && r[i].adapter != want) || strcmp(keys[i], fam[k]) ||
					!isfinite(r[i].v[q]))
					continue;
				s += r[i].v[q];
				cnt++;
			}
			if (cnt) x[c++] = s / (double) cnt;
		}
		double sum = 0;
		for (size_t k = 0; k < c; k++) sum += x[k];
		qsort(x, c, sizeof *x, cmp_dbl);
		cJSON* e = cJSON_AddObjectToObject(m, PF_NAME[q]);
		cJSON_AddNumberToObject(e, "mean", rnz(c ? sum / (double) c : NAN));
		cJSON_AddNumberToObject(
			e, "median",
			rnz(!c      ? NAN
				: c % 2 ? x[c / 2]
						: (x[c / 2 - 1] + x[c / 2]) / 2)
		);
		cJSON_AddNumberToObject(e, "min", rnz(c ? x[0] : NAN));
		cJSON_AddNumberToObject(e, "max", rnz(c ? x[c - 1] : NAN));
	}
	free(keys);
	free(fam);
	free(x);
}

static int json_name(const struct dirent* e) {
	size_t l = strlen(e->d_name);
	return e->d_name[0] != '.' && l > 5 && !strcmp(e->d_name + l - 5, ".json");
}

// every profile file: corpus runs are <binary>.json, adapter workloads adapt-<adapter>-<size>.json
static void put_profiles(cJSON* root, const char* keep) {
	char dir[1024];
	snprintf(dir, sizeof dir, "%s/m13/profile", keep);
	cJSON* o = cJSON_AddObjectToObject(root, "access_profiles");
	struct dirent** ls = NULL;
	int n = scandir(dir, &ls, json_name, alphasort);
	pfrow* r = n > 0 ? calloc((size_t) n, sizeof *r) : NULL;
	size_t nr = 0;
	for (int i = 0; i < n; i++) {
		char p[1400];
		snprintf(p, sizeof p, "%s/%s", dir, ls[i]->d_name);
		if (r && pf_read(p, &r[nr]) == 0) nr++;
		free(ls[i]);
	}
	free(ls);
	pf_summary(o, r, nr, -1);
	pf_summary(cJSON_AddObjectToObject(o, "corpus"), r, nr, 0);
	pf_summary(cJSON_AddObjectToObject(o, "adapters"), r, nr, 1);
	free(r);
}

int dm_m13_analysis_run(const char* keep_dir, const char* out_json, dm_error* err) {
	if (!keep_dir || !out_json) return dm_err_set(err, DM_EINVAL, "m13: bad arguments");
	ctx13 c;
	memset(&c, 0, sizeof c);
	char sp[1024];
	snprintf(sp, sizeof sp, "%s/snap_stats.jsonl", keep_dir);
	load_stats13(&c, sp);
	static const char* const subs[V_N] = {"rows", "rows", "rows", "init-rows", "rows-validation"};
	vacc v[V_N];
	memset(v, 0, sizeof v);
	int rc = DM_OK;
	double t0 = dm_mono();
	for (int i = 0; i < V_N && rc == DM_OK; i++)
		rc = run_view(&v[i], &c, keep_dir, subs[i], i, i != V_INIT, err);
	bench13 b;
	if (rc == DM_OK) run_bench(&b);
	cJSON* root = rc == DM_OK ? cJSON_CreateObject() : NULL;
	if (root) {
		cJSON_AddStringToObject(root, "outcome", "M13");
		cJSON_AddNumberToObject(root, "version", DM_M13_VERSION);
		cJSON_AddNumberToObject(root, "generated_at", (double) dm_now());
		cJSON_AddStringToObject(
			root, "note",
			"offline: representation classes and modeled access cost "
			"from priced rows; no execution profile joined. Test split excluded. Amplification is "
			"bytes "
			"materialized per uniformly random byte read; latencies are background measurements"
		);
		cJSON* bj = cJSON_AddObjectToObject(root, "get_ns_median");
		cJSON_AddNumberToObject(bj, "raw", rnz(b.raw));
		cJSON_AddNumberToObject(bj, "direct_k0", rnz(b.da0));
		cJSON_AddNumberToObject(bj, "direct_sparse_k300", rnz(b.da_sparse));
		cJSON_AddNumberToObject(bj, "direct_bitmap_k2000", rnz(b.da_bitmap));
		cJSON_AddNumberToObject(bj, "exact_sparse_k300", rnz(b.exact_sparse));
		cJSON_AddNumberToObject(bj, "exact_bitmap_k2000", rnz(b.exact_bitmap));
		cJSON* dj = cJSON_AddObjectToObject(root, "full_decode_ns_median");
		static const char* const PN[DM_NPRED] = {"zero",  "const", "module",  "temporal", "tdelta",
												 "match", "lut",   "stride1", "stridec",  "up",
												 "med",   "w32",   "w64",     "zstd1",    "raw"};
		for (int p = 0; p < DM_NPRED; p++)
			cJSON_AddNumberToObject(dj, PN[p], rnz(c.dec_w[p] > 0 ? c.dec_ns[p] / c.dec_w[p] : 0));
		cJSON* vj = cJSON_AddObjectToObject(root, "views");
		for (int i = 0; i < V_N; i++) {
			cJSON* vo = cJSON_AddObjectToObject(vj, VIEW_NAME[i]);
			cJSON_AddStringToObject(vo, "population", VIEW_POP[i]);
			put_view(vo, &v[i], &c, &b);
		}
		put_profiles(root, keep_dir);
		put_simulation(root, keep_dir);
		put_frontier(root, keep_dir);
		put_lab(root);
		cJSON_AddNumberToObject(root, "stats_lines", (double) c.stats_lines);
		cJSON_AddNumberToObject(root, "seconds", rnz(dm_mono() - t0));
		char* s = cJSON_PrintUnformatted(root);
		rc = s ? dm_write_file(out_json, s, strlen(s), err)
			   : dm_err_set(err, DM_ENOMEM, "m13: out of memory");
		free(s);
		cJSON_Delete(root);
	}
	else if (rc == DM_OK)
		rc = dm_err_set(err, DM_ENOMEM, "m13: out of memory");
	for (int i = 0; i < V_N; i++) {
		free(v[i].f);
		free(v[i].keys);
		free(v[i].slot);
	}
	free(c.s);
	free(c.ps);
	return rc;
}

// #endregion

// #region access profile

typedef struct {
	dm_row_sink base;
	dm_row* r;
	size_t n, cap;
} rowvec;

static int rv_put(dm_row_sink* sk, const dm_row* row) {
	rowvec* v = (rowvec*) sk;
	if (v->n == v->cap) {
		size_t nc = v->cap ? v->cap * 2 : 4096;
		dm_row* t = realloc(v->r, nc * sizeof *t);
		if (!t) return DM_ENOMEM;
		v->r = t;
		v->cap = nc;
	}
	v->r[v->n++] = *row;
	return 0;
}

// a u64 counter of the counter memory; offsets are 8-aligned, so one never crosses a page
static uint64_t ctr(const dm_mem* m, uint64_t off) {
	if (!m || off + 8 > m->size) return 0;
	const uint8_t* p = dm_mem_page(m, (uint32_t) (off / DM_PAGE));
	if (!p) return 0;
	uint64_t v;
	memcpy(&v, p + off % DM_PAGE, 8);
	return v;
}

static int cmp_desc_u64(const void* a, const void* b) {
	uint64_t x = *(const uint64_t*) a, y = *(const uint64_t*) b;
	return x < y ? 1 : x > y ? -1 : 0;
}

// how many of the sorted (descending) counts cover share of their sum
static uint64_t cover(const uint64_t* v, size_t n, double share) {
	double tot = 0;
	for (size_t i = 0; i < n; i++) tot += (double) v[i];
	if (tot <= 0) return 0;
	double run = 0;
	for (size_t i = 0; i < n; i++) {
		run += (double) v[i];
		if (run >= share * tot) return i + 1;
	}
	return n;
}

enum
{
	PP_ORA,
	PP_DIR,
	PP_DOB,
	PP_N
};
static const int PP_POL[PP_N] = {P_ORA_STD, P_DIR_STD, P_DOB_STD};

int dm_m13_profile(const dm_m13_profile_in* in, dm_buf* out, dm_error* err) {
	if (!in || !in->mem0 || !in->counters || !out)
		return dm_err_set(err, DM_EINVAL, "m13 profile: bad arguments");
	const dm_mem* m = in->mem0;
	size_t np = m->npages;
	dm_price_cfg pc = {
		.bin_id = in->bin_id,
		.snap_id = 0,
		.family = in->family,
		.split = 0,
		.sample_threshold = 1 << 30,
		.verify = 0,
		.time_decode_every = 0,
		.parent_live = NULL
	};
	rowvec rv = {{rv_put, NULL}, NULL, 0, 0};
	dm_price_stats ps;
	memset(&ps, 0, sizeof ps);
	int rc = dm_price_snapshot(&pc, m, NULL, in->module_img, in->live, &rv.base, NULL, &ps, err);
	dm_m13_rec* recs = rc ? NULL : malloc((rv.n ? rv.n : 1) * sizeof *recs);
	if (!rc && !recs) rc = dm_err_set(err, DM_ENOMEM, "m13 profile: out of memory");
	dm_m13_stats ms;
	if (!rc) rc = dm_m13_snapshot(m, in->live, rv.r, rv.n, 0, recs, &ms, err);
	uint64_t *rd = calloc(np + 1, sizeof *rd), *wr = calloc(np + 1, sizeof *wr);
	uint64_t* acc = calloc(np + 1, sizeof *acc);
	uint8_t *cls = calloc((np + 1) * PP_N, 1), *opred = calloc(np + 1, 1);
	float *cost = calloc((np + 1) * PP_N, sizeof *cost),
		  *amp = calloc((np + 1) * PP_N, sizeof *amp);
	if (!rc && (!rd || !wr || !acc || !cls || !cost || !amp || !opred))
		rc = dm_err_set(err, DM_ENOMEM, "m13 profile: out of memory");
	if (rc) goto done;
	// pages without a row are zero pages: implicit, 4 bytes
	for (size_t p = 0; p < np; p++)
		for (int k = 0; k < PP_N; k++) {
			cls[p * PP_N + k] = C_IMPL;
			cost[p * PP_N + k] = 4;
		}
	chainst ch = {-2, {0}};
	for (size_t i = 0; i < rv.n; i++) {
		const dm_row* r = &rv.r[i];
		if (r->page >= np) continue;
		uint16_t c[NCAND];
		for (int k = 0; k < DM_NPRED; k++) c[k] = r->cost[k] > NA ? NA : r->cost[k];
		c[DM_P_RAW] = NA;
		for (int k = 0; k < DM_DA_N; k++) c[DM_NPRED + k] = recs[i].cost[k];
		int contiguous = (int) r->page == ch.prev_page + 1 && !(r->flags & DM_ROW_KEYFRAME);
		for (int k = 0; k < PP_N; k++) {
			double a;
			pick pk = pol_page(PP_POL[k], c, 1, r->live != 0, contiguous, &ch, &a);
			cls[r->page * PP_N + k] = (uint8_t) pk.cls;
			cost[r->page * PP_N + k] = (float) pk.cost;
			amp[r->page * PP_N + k] = (float) a;
			// a direct-access predictor has no DM_P_* id; module is the nearest self form for
			// decode cost
			if (k == PP_ORA)
				opred[r->page] = (uint8_t) (pk.cand < DM_NPRED ? pk.cand : DM_P_MODULE);
		}
		ch.prev_page = (int) r->page;
	}
	for (size_t p = 0; in->classes && p < np && p < (1u << 20); p++) {
		uint32_t b = (uint32_t) cost[p * PP_N + PP_ORA];
		uint8_t c = cls[p * PP_N + PP_ORA];
		uint8_t rec[8] = {
			(uint8_t) b,
			(uint8_t) (b >> 8),
			(uint8_t) (b >> 16),
			(uint8_t) (b >> 24),
			(uint8_t) (c == C_IMPL || c == C_SELF || c == C_REF),
			opred[p],
			0,
			0
		};
		if (dm_buf_put(in->classes, rec, 8)) {
			rc = dm_err_set(err, DM_ENOMEM, "m13 profile: out of memory");
			goto done;
		}
	}
	double R = 0, W = 0, touched = 0, rpages = 0, wpages = 0;
	double acls[PP_N][C_N], ramp[PP_N];
	memset(acls, 0, sizeof acls);
	memset(ramp, 0, sizeof ramp);
	// retained bytes: the oracle everywhere; touched pages native; touched pages native only when
	// their best form must be materialized to read (direct forms stay derived); also written pages
	// native; touched pages held in a random-access form (or native)
	enum
	{
		RT_ORACLE,
		RT_TOUCHED_NATIVE,
		RT_TOUCHED_MAT_NATIVE,
		RT_WRITTEN_NATIVE,
		RT_TOUCHED_DIRECT,
		RT_N
	};
	static const char* const RT_NAME[RT_N] = {
		"oracle_std", "touched_native", "touched_materialized_native",
		"written_or_materialized_native", "touched_direct"
	};
	double ret[RT_N] = {0};
	for (size_t p = 0; p < np; p++) {
		rd[p] = ctr(in->counters, DM_INSTR_READS + 8ull * p);
		wr[p] = ctr(in->counters, DM_INSTR_WRITES + 8ull * p);
		acc[p] = rd[p] + wr[p];
		R += (double) rd[p];
		W += (double) wr[p];
		touched += acc[p] > 0;
		rpages += rd[p] > 0;
		wpages += wr[p] > 0;
		for (int k = 0; k < PP_N; k++) {
			acls[k][cls[p * PP_N + k]] += (double) acc[p];
			ramp[k] += (double) rd[p] * amp[p * PP_N + k];
		}
		int oc = cls[p * PP_N + PP_ORA];
		int mat = oc == C_SEQ || oc == C_SEQL || oc == C_BLOCK;
		double oc_cost = cost[p * PP_N + PP_ORA];
		ret[RT_ORACLE] += oc_cost;
		ret[RT_TOUCHED_NATIVE] += acc[p] ? DM_PAGE : oc_cost;
		ret[RT_TOUCHED_MAT_NATIVE] += acc[p] && mat ? DM_PAGE : oc_cost;
		ret[RT_WRITTEN_NATIVE] += wr[p] || (acc[p] && mat) ? DM_PAGE : oc_cost;
		ret[RT_TOUCHED_DIRECT] += acc[p] ? cost[p * PP_N + PP_DIR] : oc_cost;
	}
	double logical = (double) np * DM_PAGE;
	uint64_t* hs = malloc((np + 1) * sizeof *hs);
	size_t ns = in->nsites < DM_INSTR_SITE_CAP ? in->nsites : DM_INSTR_SITE_CAP + 1;
	uint64_t* sv = malloc((ns + 1) * sizeof *sv);
	if (!hs || !sv) {
		free(hs);
		free(sv);
		rc = dm_err_set(err, DM_ENOMEM, "m13 profile: out of memory");
		goto done;
	}
	memcpy(hs, acc, np * sizeof *hs);
	qsort(hs, np, sizeof *hs, cmp_desc_u64);
	size_t executed = 0;
	for (size_t i = 0; i < ns; i++) {
		sv[i] = ctr(in->counters, DM_INSTR_SITES + 8ull * i);
		executed += sv[i] > 0;
	}
	qsort(sv, ns, sizeof *sv, cmp_desc_u64);
	cJSON* o = cJSON_CreateObject();
	if (!o) {
		free(hs);
		free(sv);
		rc = dm_err_set(err, DM_ENOMEM, "m13 profile: out of memory");
		goto done;
	}
	cJSON_AddNumberToObject(o, "profile_version", DM_M13_PROFILE_VERSION);
	cJSON_AddNumberToObject(o, "bin_id", (double) in->bin_id);
	cJSON_AddNumberToObject(o, "family", in->family);
	if (in->wfamily && *in->wfamily) cJSON_AddStringToObject(o, "wfamily", in->wfamily);
	cJSON_AddStringToObject(o, "input", in->input ? in->input : "");
	cJSON_AddNumberToObject(o, "fuel", (double) in->fuel);
	cJSON_AddNumberToObject(o, "pages", (double) np);
	cJSON_AddNumberToObject(o, "reads", R);
	cJSON_AddNumberToObject(o, "writes", W);
	cJSON_AddNumberToObject(o, "pages_touched", touched);
	cJSON_AddNumberToObject(o, "pages_read", rpages);
	cJSON_AddNumberToObject(o, "pages_written", wpages);
	cJSON* hot = cJSON_AddObjectToObject(o, "hot_pages");
	cJSON_AddNumberToObject(hot, "p50", (double) cover(hs, np, 0.5));
	cJSON_AddNumberToObject(hot, "p90", (double) cover(hs, np, 0.9));
	cJSON_AddNumberToObject(hot, "p99", (double) cover(hs, np, 0.99));
	cJSON_AddNumberToObject(hot, "p999", (double) cover(hs, np, 0.999));
	static const char* const PP_NAME[PP_N] = {"oracle_std", "direct_std", "direct_or_zstd_std"};
	cJSON* ac = cJSON_AddObjectToObject(o, "access_share_by_class");
	cJSON* ra = cJSON_AddObjectToObject(o, "materialized_bytes_per_read_weighted");
	for (int k = 0; k < PP_N; k++) {
		cJSON* x = cJSON_AddObjectToObject(ac, PP_NAME[k]);
		for (int c = 0; c < C_N; c++)
			cJSON_AddNumberToObject(x, CLS_NAME[c], rnz(R + W > 0 ? acls[k][c] / (R + W) : 0));
		cJSON_AddNumberToObject(ra, PP_NAME[k], rnz(R > 0 ? ramp[k] / R : 0));
	}
	cJSON* rt = cJSON_AddObjectToObject(o, "expansion");
	for (int k = 0; k < RT_N; k++)
		cJSON_AddNumberToObject(rt, RT_NAME[k], rnz(ret[k] > 0 ? logical / ret[k] : 0));
	cJSON* si = cJSON_AddObjectToObject(o, "sites");
	cJSON_AddNumberToObject(si, "instrumented", in->nsites);
	cJSON_AddNumberToObject(si, "skipped", in->skipped_sites);
	cJSON_AddNumberToObject(si, "executed", (double) executed);
	cJSON_AddNumberToObject(si, "p90", (double) cover(sv, ns, 0.9));
	cJSON_AddNumberToObject(si, "p99", (double) cover(sv, ns, 0.99));
	cJSON_AddNumberToObject(o, "direct_access_wins", (double) ms.wins);
	char* txt = cJSON_PrintUnformatted(o);
	cJSON_Delete(o);
	free(hs);
	free(sv);
	if (!txt) {
		rc = dm_err_set(err, DM_ENOMEM, "m13 profile: out of memory");
		goto done;
	}
	rc = dm_buf_put(out, txt, strlen(txt));
	if (!rc) rc = dm_buf_put(out, "\n", 1);
	free(txt);
done:
	free(rv.r);
	free(recs);
	free(rd);
	free(wr);
	free(acc);
	free(cls);
	free(opred);
	free(cost);
	free(amp);
	return rc;
}

// #endregion
