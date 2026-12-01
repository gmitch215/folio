#include <stdlib.h>
#include <string.h>

#include "codec2.h"

// rice codes with an escape: L ones, then B raw bits
#define POS_L 24
#define POS_B 13
#define VAL_L 24
#define VAL_B 8
#define RUN_L 16
#define RUN_B 13
#define RICE_MAX 12 // positions, runs and XR values
#define KV_MAX 63   // WR residual parameter
#define PAGE_BYTES ((int) DM_PAGE)
// decode p99 passes 20 us above this many exceptions; the decoder still accepts a whole page
#define XR_MAX_EXCEPTIONS 512
#define WR_HDR 6
#define WR_PREFIX 128
#define WR_TOP 4

// ---------------- bits, most significant first ----------------

typedef struct {
	uint8_t* p;
	size_t cap;
	size_t bit;
} bitw;

static void put_bit(bitw* w, int b) {
	if ((w->bit >> 3) < w->cap && b) w->p[w->bit >> 3] |= (uint8_t) (0x80u >> (w->bit & 7));
	w->bit++;
}

static void put_bits(bitw* w, uint64_t v, int n) {
	for (int i = n - 1; i >= 0; i--) put_bit(w, (int) ((v >> i) & 1));
}

static void rice_put(bitw* w, uint64_t z, int k, int L, int B) {
	uint64_t q = z >> k;
	if (q < (uint64_t) L) {
		for (uint64_t i = 0; i < q; i++) put_bit(w, 1);
		put_bit(w, 0);
		put_bits(w, z, k);
	}
	else {
		for (int i = 0; i < L; i++) put_bit(w, 1);
		put_bits(w, z, B);
	}
}

static uint64_t rice_cost(uint64_t z, int k, int L, int B) {
	uint64_t q = z >> k;
	return q < (uint64_t) L ? q + 1 + (uint64_t) k : (uint64_t) (L + B);
}

typedef struct {
	const uint8_t* p;
	size_t n; // bytes
	size_t bit;
} bitr;

static int get_bit(bitr* r, int* b) {
	if (r->bit >= r->n * 8) return DM_EINVAL;
	*b = (r->p[r->bit >> 3] >> (7 - (r->bit & 7))) & 1;
	r->bit++;
	return DM_OK;
}

static int get_bits(bitr* r, int n, uint64_t* v) {
	uint64_t x = 0;
	int b = 0;
	for (int i = 0; i < n; i++) {
		if (get_bit(r, &b)) return DM_EINVAL;
		x = (x << 1) | (uint64_t) b;
	}
	*v = x;
	return DM_OK;
}

static int rice_get(bitr* r, int k, int L, int B, uint64_t* z) {
	int q = 0, b = 0;
	while (q < L) {
		if (get_bit(r, &b)) return DM_EINVAL;
		if (!b) break;
		q++;
	}
	if (q < L) {
		uint64_t low = 0;
		if (get_bits(r, k, &low)) return DM_EINVAL;
		*z = ((uint64_t) q << k) | low;
		return DM_OK;
	}
	return get_bits(r, B, z);
}

// the stream must end on its last byte, and the padding after the last bit must be zero
static int bits_done(const bitr* r) {
	size_t used = (r->bit + 7) / 8;
	if (used != r->n) return DM_EINVAL;
	for (size_t i = r->bit; i < used * 8; i++)
		if ((r->p[i >> 3] >> (7 - (i & 7))) & 1) return DM_EINVAL;
	return DM_OK;
}

// ---------------- bytes and varints ----------------

static uint8_t zz8(uint8_t d) {
	return (uint8_t) ((d << 1) ^ ((d & 0x80) ? 0xff : 0x00));
}

static uint8_t unzz8(uint8_t z) {
	return (uint8_t) ((z >> 1) ^ ((z & 1) ? 0xff : 0x00));
}

// a minimal varint of at most two bytes: 0 to 16383
static size_t varint_len(uint32_t v) {
	return v < 128 ? 1 : 2;
}

static void varint_put(uint8_t* out, uint32_t v) {
	if (v < 128) {
		out[0] = (uint8_t) v;
		return;
	}
	out[0] = (uint8_t) (0x80 | (v & 127));
	out[1] = (uint8_t) (v >> 7);
}

static int varint_get(const uint8_t* f, size_t n, size_t* i, uint32_t* v) {
	if (*i >= n) return DM_EINVAL;
	uint32_t b0 = f[(*i)++];
	if (!(b0 & 0x80)) {
		*v = b0;
		return DM_OK;
	}
	if (*i >= n) return DM_EINVAL;
	uint32_t b1 = f[(*i)++];
	if (b1 == 0) return DM_EINVAL; // a minimal varint never ends in a zero high byte
	*v = (b0 & 127) | (b1 << 7);
	return DM_OK;
}

static uint8_t base_at(const uint8_t* ref, uint8_t cv, int i) {
	return ref ? ref[i] : cv;
}

// the XR reference kind on the wire
#define XR_KIND_MODULE 0
#define XR_KIND_PARENT 1
#define XR_KIND_CONST 2

static int wc_of(int width) {
	return width == 1 ? 0 : width == 2 ? 1 : width == 4 ? 2 : width == 8 ? 3 : -1;
}

// ---------------- XR: exact reference plus exceptions ----------------
// frame: [34][ref kind][pos<<4 | val][varint k][cv if const][pos params][val param][bits]
// positions come first in the bit stream, then one value per position. k = 0 is the exact
// reference: no params and no bits.

typedef struct {
	int kind, k;
	const uint8_t* ref;
	uint8_t cv;
} xr_in;

static void xr_pos_gap(const uint16_t* pos, int k, int* bk, uint64_t* bits) {
	*bits = UINT64_MAX;
	for (int kk = 0; kk <= RICE_MAX; kk++) {
		uint64_t t = 0;
		int prev = -1;
		for (int j = 0; j < k; j++) {
			t += rice_cost((uint64_t) (pos[j] - (prev + 1)), kk, POS_L, POS_B);
			prev = pos[j];
		}
		if (t < *bits) {
			*bits = t;
			*bk = kk;
		}
	}
}

// the next run of consecutive positions from index j; returns the index after the run
static int run_next(const uint16_t* pos, int k, int j, int* prevnext, uint64_t* rs, uint64_t* rl) {
	int s = j;
	while (j + 1 < k && pos[j + 1] == pos[j] + 1) j++;
	*rs = (uint64_t) (pos[s] - *prevnext);
	*rl = (uint64_t) (j - s);
	*prevnext = pos[j] + 1;
	return j + 1;
}

static void xr_pos_run(const uint16_t* pos, int k, int* nr, int* bks, int* bkl, uint64_t* bits) {
	uint64_t cs[RICE_MAX + 1] = {0}, cl[RICE_MAX + 1] = {0};
	int count = 0, prevnext = 0;
	for (int j = 0; j < k;) {
		uint64_t rs = 0, rl = 0;
		j = run_next(pos, k, j, &prevnext, &rs, &rl);
		count++;
		for (int kk = 0; kk <= RICE_MAX; kk++) {
			cs[kk] += rice_cost(rs, kk, POS_L, POS_B);
			cl[kk] += rice_cost(rl, kk, POS_L, POS_B);
		}
	}
	uint64_t bs = UINT64_MAX, bl = UINT64_MAX;
	*bks = 0;
	*bkl = 0;
	for (int kk = 0; kk <= RICE_MAX; kk++) {
		if (cs[kk] < bs) {
			bs = cs[kk];
			*bks = kk;
		}
		if (cl[kk] < bl) {
			bl = cl[kk];
			*bkl = kk;
		}
	}
	*nr = count;
	*bits = bs + bl;
}

static uint8_t xr_val_z(int vm, const uint8_t* x, const uint16_t* pos, int j, const xr_in* in) {
	uint8_t v = x[pos[j]];
	uint8_t b = vm == 1 ? base_at(in->ref, in->cv, pos[j]) : (j ? x[pos[j - 1]] : 0);
	return zz8((uint8_t) (v - b));
}

static void xr_val_best(
	int vm, const uint8_t* x, const uint16_t* pos, int k, const xr_in* in, int* bk, uint64_t* bits
) {
	*bk = 0;
	if (vm == 0) {
		*bits = 8u * (uint64_t) k;
		return;
	}
	*bits = UINT64_MAX;
	for (int kk = 0; kk <= RICE_MAX; kk++) {
		uint64_t t = 0;
		for (int j = 0; j < k; j++) t += rice_cost(xr_val_z(vm, x, pos, j, in), kk, VAL_L, VAL_B);
		if (t < *bits) {
			*bits = t;
			*bk = kk;
		}
	}
}

static size_t xr_head(const xr_in* in, int pm, int vm, int nr) {
	size_t h = 3 + varint_len((uint32_t) in->k) + (in->kind == XR_KIND_CONST ? 1 : 0);
	if (in->k) {
		if (pm == 0)
			h += 1;
		else if (pm == 1)
			h += varint_len((uint32_t) nr) + 2;
		if (vm) h += 1;
	}
	return h;
}

// builds the exception list, picks the cheapest position and value codings by exact size, and
// writes the frame when emit is set. Returns the frame length or a negative DM_E code.
static int xr_run(
	const uint8_t* x, const xr_in* in, const uint8_t* cover, uint8_t* out, size_t cap, int emit
) {
	uint16_t pos[PAGE_BYTES];
	int k = 0;
	for (int i = 0; i < PAGE_BYTES; i++)
		if ((!cover || !cover[i]) && x[i] != base_at(in->ref, in->cv, i)) pos[k++] = (uint16_t) i;

	if (k == 0) {
		size_t h = xr_head(in, 0, 0, 0);
		if (!emit) return (int) h;
		if (h > cap) return DM_ELIMIT;
		out[0] = DM2_XR;
		out[1] = (uint8_t) in->kind;
		out[2] = 0;
		varint_put(out + 3, 0);
		if (in->kind == XR_KIND_CONST) out[h - 1] = in->cv;
		return (int) h;
	}

	int kg = 0, nr = 0, krs = 0, krl = 0;
	uint64_t pbits[3] = {0, 0, (uint64_t) PAGE_BYTES}, vbits[3] = {0, 0, 0};
	int nrs[3] = {0, 0, 0}, vk[3] = {0, 0, 0};
	xr_pos_gap(pos, k, &kg, &pbits[0]);
	xr_pos_run(pos, k, &nr, &krs, &krl, &pbits[1]);
	nrs[1] = nr;
	for (int vm = 0; vm < 3; vm++) xr_val_best(vm, x, pos, k, in, &vk[vm], &vbits[vm]);

	size_t best = SIZE_MAX;
	int bpm = 0, bvm = 0;
	for (int pm = 0; pm < 3; pm++) {
		for (int vm = 0; vm < 3; vm++) {
			size_t total =
				xr_head(in, pm, vm, nrs[pm]) + (size_t) ((pbits[pm] + vbits[vm] + 7) / 8);
			if (total < best) {
				best = total;
				bpm = pm;
				bvm = vm;
			}
		}
	}
	if (!emit) return (int) best;
	if (best > cap) return DM_ELIMIT;

	size_t h = xr_head(in, bpm, bvm, nrs[bpm]);
	size_t i = 0;
	out[i++] = DM2_XR;
	out[i++] = (uint8_t) in->kind;
	out[i++] = (uint8_t) (bpm << 4 | bvm);
	varint_put(out + i, (uint32_t) k);
	i += varint_len((uint32_t) k);
	if (in->kind == XR_KIND_CONST) out[i++] = in->cv;
	if (bpm == 0) {
		out[i++] = (uint8_t) kg;
	}
	else if (bpm == 1) {
		varint_put(out + i, (uint32_t) nrs[1]);
		i += varint_len((uint32_t) nrs[1]);
		out[i++] = (uint8_t) krs;
		out[i++] = (uint8_t) krl;
	}
	if (bvm) out[i++] = (uint8_t) vk[bvm];
	if (i != h) return DM_EINVAL;

	memset(out + h, 0, best - h);
	bitw w = {out + h, best - h, 0};
	if (bpm == 0) {
		int prev = -1;
		for (int j = 0; j < k; j++) {
			rice_put(&w, (uint64_t) (pos[j] - (prev + 1)), kg, POS_L, POS_B);
			prev = pos[j];
		}
	}
	else if (bpm == 1) {
		int prevnext = 0;
		for (int j = 0; j < k;) {
			uint64_t rs = 0, rl = 0;
			j = run_next(pos, k, j, &prevnext, &rs, &rl);
			rice_put(&w, rs, krs, POS_L, POS_B);
			rice_put(&w, rl, krl, POS_L, POS_B);
		}
	}
	else {
		int j = 0;
		for (int q = 0; q < PAGE_BYTES; q++) {
			int hit = j < k && pos[j] == q;
			if (hit) j++;
			put_bit(&w, hit);
		}
	}
	for (int j = 0; j < k; j++) {
		if (bvm == 0)
			put_bits(&w, x[pos[j]], 8);
		else
			rice_put(&w, xr_val_z(bvm, x, pos, j, in), vk[bvm], VAL_L, VAL_B);
	}
	if (w.bit != pbits[bpm] + vbits[bvm] || (w.bit + 7) / 8 != best - h) return DM_EINVAL;
	return (int) best;
}

// f starts at the kind byte, after the member id; a DM frame embeds this body after its ops, and
// passes the bytes its ops cover so no exception lands on one
static int xr_decode_body(
	const uint8_t* f, size_t n, const dm2_ctx* c, uint8_t* page, const uint8_t* cover
) {
	if (n < 3) return DM_EINVAL;
	int kind = f[0];
	if (kind > XR_KIND_CONST) return DM_EINVAL;
	int pm = f[1] >> 4, vm = f[1] & 15;
	if (pm > 2 || vm > 2) return DM_EINVAL;
	size_t i = 2;
	uint32_t k = 0;
	if (varint_get(f, n, &i, &k) || k > PAGE_BYTES) return DM_EINVAL;

	uint8_t cv = 0;
	const uint8_t* ref = NULL;
	if (kind == XR_KIND_CONST) {
		if (i >= n) return DM_EINVAL;
		cv = f[i++];
	}
	else if (kind == XR_KIND_MODULE) {
		if (!c->module) return DM_EINVAL;
		ref = c->module;
	}
	else {
		if (!c->parent) return DM_EINVAL;
		ref = c->parent;
	}

	int kg = 0, krs = 0, krl = 0, kv = 0;
	uint32_t nr = 0;
	if (k == 0) {
		if (pm || vm) return DM_EINVAL;
	}
	else {
		if (pm == 0) {
			if (i >= n) return DM_EINVAL;
			kg = f[i++];
			if (kg > RICE_MAX) return DM_EINVAL;
		}
		else if (pm == 1) {
			if (varint_get(f, n, &i, &nr) || nr < 1 || nr > k) return DM_EINVAL;
			if (i + 2 > n) return DM_EINVAL;
			krs = f[i++];
			krl = f[i++];
			if (krs > RICE_MAX || krl > RICE_MAX) return DM_EINVAL;
		}
		if (vm) {
			if (i >= n) return DM_EINVAL;
			kv = f[i++];
			if (kv > RICE_MAX) return DM_EINVAL;
		}
	}
	if (i > n) return DM_EINVAL;

	if (ref)
		memcpy(page, ref, PAGE_BYTES);
	else
		memset(page, cv, PAGE_BYTES);
	if (k == 0) return n == i ? DM_OK : DM_EINVAL;

	uint16_t pos[PAGE_BYTES];
	bitr r = {f + i, n - i, 0};
	uint32_t cnt = 0;
	if (pm == 0) {
		int64_t p = -1;
		for (cnt = 0; cnt < k; cnt++) {
			uint64_t g = 0;
			if (rice_get(&r, kg, POS_L, POS_B, &g)) return DM_EINVAL;
			p += 1 + (int64_t) g;
			if (p >= PAGE_BYTES) return DM_EINVAL;
			pos[cnt] = (uint16_t) p;
		}
	}
	else if (pm == 1) {
		int64_t prevnext = 0;
		for (uint32_t run = 0; run < nr; run++) {
			uint64_t rs = 0, rl = 0;
			if (rice_get(&r, krs, POS_L, POS_B, &rs)) return DM_EINVAL;
			if (rice_get(&r, krl, POS_L, POS_B, &rl)) return DM_EINVAL;
			int64_t start = prevnext + (int64_t) rs;
			int64_t end = start + (int64_t) rl;
			if (end >= PAGE_BYTES || cnt + rl + 1 > k) return DM_EINVAL;
			for (int64_t t = start; t <= end; t++) pos[cnt++] = (uint16_t) t;
			prevnext = end + 1;
		}
		if (cnt != k) return DM_EINVAL;
	}
	else {
		for (int q = 0; q < PAGE_BYTES; q++) {
			int b = 0;
			if (get_bit(&r, &b)) return DM_EINVAL;
			if (!b) continue;
			if (cnt >= k) return DM_EINVAL;
			pos[cnt++] = (uint16_t) q;
		}
		if (cnt != k) return DM_EINVAL;
	}

	if (cover)
		for (uint32_t j = 0; j < k; j++)
			if (cover[pos[j]]) return DM_EINVAL;

	uint8_t prev = 0;
	for (uint32_t j = 0; j < k; j++) {
		uint8_t v = 0;
		if (vm == 0) {
			uint64_t raw = 0;
			if (get_bits(&r, 8, &raw)) return DM_EINVAL;
			v = (uint8_t) raw;
		}
		else {
			uint64_t z = 0;
			if (rice_get(&r, kv, VAL_L, VAL_B, &z)) return DM_EINVAL;
			uint8_t d = unzz8((uint8_t) z);
			uint8_t b = vm == 1 ? page[pos[j]] : prev;
			v = (uint8_t) (b + d);
		}
		page[pos[j]] = v;
		prev = v;
	}
	return bits_done(&r);
}

static int xr_decode(const uint8_t* f, size_t n, const dm2_ctx* c, uint8_t* page) {
	if (n < 4) return DM_EINVAL;
	return xr_decode_body(f + 1, n - 1, c, page, NULL);
}

// ---------------- WR: word residuals ----------------
// frame: [35][width code | op<<2 | base<<3 | run<<5][pred][lag][kr][kv][bits]
// base 0 none, 1 module, 2 parent; op 0 subtracts the base word, 1 xors it; pred 1 is order 1,
// 2 order 2, 3 order 3 and 4 Fibonacci, all over y[j - lag]. Residuals are zigzagged for op 0. In
// run mode, each nonzero residual is preceded by the zero run before it, and a final zero run
// ends the stream when the page ends on zeros.

static const int wr_width[4] = {1, 2, 4, 8};
static const int wr_nlags[4] = {5, 3, 10, 7};
static const int wr_lags[4][10] = {
	{1, 2, 3, 4, 8, 0, 0, 0, 0, 0},
	{1, 2, 4, 0, 0, 0, 0, 0, 0, 0},
	{1, 2, 3, 4, 5, 6, 8, 10, 12, 16},
	{1, 2, 3, 4, 5, 6, 8, 0, 0, 0}
};

static int wr_lag_ok(int wc, int lag) {
	for (int i = 0; i < wr_nlags[wc]; i++)
		if (wr_lags[wc][i] == lag) return 1;
	return 0;
}

static uint64_t wr_mask(int w) {
	return w == 8 ? UINT64_MAX : (((uint64_t) 1 << (8 * w)) - 1);
}

static uint64_t word_at(const uint8_t* p, int w, int j) {
	uint64_t v = 0;
	for (int t = w - 1; t >= 0; t--) v = (v << 8) | p[j * w + t];
	return v;
}

static void word_put(uint8_t* p, int w, int j, uint64_t v) {
	for (int t = 0; t < w; t++) p[j * w + t] = (uint8_t) (v >> (8 * t));
}

static uint64_t wr_zig(uint64_t d, int w, uint64_t mask) {
	uint64_t sgn = (d >> (8 * w - 1)) & 1;
	return ((d << 1) & mask) ^ (sgn ? mask : 0);
}

static uint64_t wr_unzig(uint64_t z, uint64_t mask) {
	return ((z >> 1) ^ ((z & 1) ? UINT64_MAX : 0)) & mask;
}

static uint64_t wr_predict(int pred, uint64_t p1, uint64_t p2, uint64_t p3, uint64_t mask) {
	switch (pred) {
		case 2: return (2 * p1 - p2) & mask;
		case 3: return (3 * p1 - 3 * p2 + p3) & mask;
		case 4: return (p1 + p2) & mask;
		default: return p1 & mask;
	}
}

// the word at j after the base; y is the value the predictor sees
static uint64_t wr_y(const uint8_t* x, const uint8_t* b, int w, int op, uint64_t mask, int j) {
	uint64_t v = word_at(x, w, j);
	if (!b) return v;
	uint64_t bv = word_at(b, w, j);
	return op ? (v ^ bv) : ((v - bv) & mask);
}

static uint64_t wr_residual(
	const uint8_t* x, const uint8_t* b, int w, int op, int pred, int lag, uint64_t mask, int j
) {
	uint64_t y = wr_y(x, b, w, op, mask, j);
	uint64_t p1 = j >= lag ? wr_y(x, b, w, op, mask, j - lag) : 0;
	uint64_t p2 = pred >= 2 && j >= 2 * lag ? wr_y(x, b, w, op, mask, j - 2 * lag) : 0;
	uint64_t p3 = pred == 3 && j >= 3 * lag ? wr_y(x, b, w, op, mask, j - 3 * lag) : 0;
	uint64_t pr = wr_predict(pred, p1, p2, p3, mask);
	return op ? ((y ^ pr) & mask) : wr_zig((y - pr) & mask, w, mask);
}

static void wr_levels(int w, int* lv, int* bv) {
	*lv = 8 * w - 1 < 7 ? 7 : 8 * w - 1;
	*bv = 8 * w;
}

typedef struct {
	int runmode, kr, kv;
	uint64_t bits;
} wr_fit;

// exact residual cost of one candidate on the whole page, plain and run coded
static void wr_fit_full(const uint8_t* x, const uint8_t* b, const dm2_cand* k, wr_fit* f) {
	int w = k->width;
	int n = PAGE_BYTES / w, lv, bv;
	wr_levels(w, &lv, &bv);
	uint64_t mask = wr_mask(w);
	uint64_t cp[KV_MAX + 1] = {0}, cr[RICE_MAX + 1] = {0}, cv[KV_MAX + 1] = {0};
	uint64_t zr = 0;
	for (int j = 0; j < n; j++) {
		uint64_t z = wr_residual(x, b, w, k->op, k->pred, k->lag, mask, j);
		for (int kv = 0; kv < bv; kv++) cp[kv] += rice_cost(z, kv, lv, bv);
		if (z == 0) {
			zr++;
			continue;
		}
		for (int kr = 0; kr <= RICE_MAX; kr++) cr[kr] += rice_cost(zr, kr, RUN_L, RUN_B);
		zr = 0;
		for (int kv = 0; kv < bv; kv++) cv[kv] += rice_cost(z - 1, kv, lv, bv);
	}
	for (int kr = 0; kr <= RICE_MAX && zr; kr++) cr[kr] += rice_cost(zr, kr, RUN_L, RUN_B);

	uint64_t bp = UINT64_MAX, br = UINT64_MAX, bvv = UINT64_MAX;
	int kp = 0, kr_best = 0, kv_best = 0;
	for (int kv = 0; kv < bv; kv++) {
		if (cp[kv] < bp) {
			bp = cp[kv];
			kp = kv;
		}
		if (cv[kv] < bvv) {
			bvv = cv[kv];
			kv_best = kv;
		}
	}
	for (int kr = 0; kr <= RICE_MAX; kr++) {
		if (cr[kr] < br) {
			br = cr[kr];
			kr_best = kr;
		}
	}
	uint64_t run_bits = br + bvv;
	if (run_bits < bp) {
		f->runmode = 1;
		f->kr = kr_best;
		f->kv = kv_best;
		f->bits = run_bits;
	}
	else {
		f->runmode = 0;
		f->kr = 0;
		f->kv = kp;
		f->bits = bp;
	}
}

static size_t wr_total(const wr_fit* f) {
	return WR_HDR + (size_t) ((f->bits + 7) / 8);
}

static int bit_length(uint64_t v) {
	int n = 0;
	while (v) {
		n++;
		v >>= 1;
	}
	return n;
}

// a rough size of the first WR_PREFIX residuals, the cheaper of plain and zero-run coding; only
// used to rank candidates, so the exact fit decides the frame
static uint64_t wr_proxy(const uint8_t* x, const uint8_t* b, const dm2_cand* k, int w) {
	uint64_t mask = wr_mask(w);
	int n = PAGE_BYTES / w;
	int m = n < WR_PREFIX ? n : WR_PREFIX;
	uint64_t plain = 0, runs = 0;
	for (int j = 0; j < m; j++) {
		uint64_t z = wr_residual(x, b, w, k->op, k->pred, k->lag, mask, j);
		if (z == 0) {
			plain += 1;
			continue;
		}
		plain += (uint64_t) bit_length(z) + 1;
		runs += (uint64_t) bit_length(z - 1) + 3;
	}
	return plain < runs ? plain : runs;
}

static const uint8_t* wr_base(const dm2_ctx* c, int base) {
	if (base == 1) return c->module;
	if (base == 2) return c->parent;
	return NULL;
}

#ifndef DERIVED_DECODE_ONLY
// the best WR candidate for a page: every width, lag, predictor, base and op is ranked on a
// prefix, then the top few are fitted exactly. Returns 0, or DM_EINVAL for a null argument.
int dm2_pick_wr(const uint8_t* page, const dm2_ctx* c, dm2_cand* out) {
	if (!page || !c || !out) return DM_EINVAL;
	dm2_cand top[WR_TOP];
	uint64_t top_cost[WR_TOP];
	int ntop = 0;
	for (int wc = 0; wc < 4; wc++) {
		int w = wr_width[wc];
		for (int base = 0; base < 3; base++) {
			const uint8_t* b = wr_base(c, base);
			if (base && !b) continue;
			for (int op = 0; op < 2; op++) {
				for (int li = 0; li < wr_nlags[wc]; li++) {
					for (int pred = 1; pred <= 4; pred++) {
						dm2_cand k = {DM2_WR, base, 0, w, op, pred, wr_lags[wc][li], NULL};
						uint64_t cost = wr_proxy(page, b, &k, w);
						if (ntop == WR_TOP && cost >= top_cost[WR_TOP - 1]) continue;
						int pos = ntop < WR_TOP ? ntop : WR_TOP - 1;
						while (pos > 0 && top_cost[pos - 1] > cost) {
							top[pos] = top[pos - 1];
							top_cost[pos] = top_cost[pos - 1];
							pos--;
						}
						top[pos] = k;
						top_cost[pos] = cost;
						if (ntop < WR_TOP) ntop++;
					}
				}
			}
		}
	}
	if (ntop == 0) return DM_ENOTSUP;
	size_t best = SIZE_MAX;
	for (int t = 0; t < ntop; t++) {
		wr_fit f;
		wr_fit_full(page, wr_base(c, top[t].ref), &top[t], &f);
		size_t total = wr_total(&f);
		if (total < best) {
			best = total;
			*out = top[t];
		}
	}
	return DM_OK;
}

#endif

static int wr_run(
	const uint8_t* x, const dm2_cand* k, const dm2_ctx* c, uint8_t* out, size_t cap, int emit
) {
	int wc = wc_of(k->width);
	const uint8_t* b = wr_base(c, k->ref);
	if (wc < 0 || k->ref < DM2_REF_NONE || k->ref > DM2_REF_PARENT || (k->ref && !b))
		return DM_EINVAL;
	if (k->op < 0 || k->op > 1 || k->pred < 1 || k->pred > 4 || !wr_lag_ok(wc, k->lag))
		return DM_EINVAL;
	wr_fit f;
	wr_fit_full(x, b, k, &f);
	size_t total = wr_total(&f);
	if (!emit) return (int) total;
	if (total > cap) return DM_ELIMIT;
	int w = k->width;
	uint64_t mask = wr_mask(w);
	int lv, bv;
	wr_levels(w, &lv, &bv);
	out[0] = DM2_WR;
	out[1] = (uint8_t) (wc | k->op << 2 | k->ref << 3 | f.runmode << 5);
	out[2] = (uint8_t) k->pred;
	out[3] = (uint8_t) k->lag;
	out[4] = (uint8_t) f.kr;
	out[5] = (uint8_t) f.kv;
	memset(out + WR_HDR, 0, total - WR_HDR);
	bitw bw = {out + WR_HDR, total - WR_HDR, 0};
	int n = PAGE_BYTES / w;
	if (!f.runmode) {
		for (int j = 0; j < n; j++)
			rice_put(&bw, wr_residual(x, b, w, k->op, k->pred, k->lag, mask, j), f.kv, lv, bv);
	}
	else {
		uint64_t zr = 0;
		for (int j = 0; j < n; j++) {
			uint64_t z = wr_residual(x, b, w, k->op, k->pred, k->lag, mask, j);
			if (z == 0) {
				zr++;
				continue;
			}
			rice_put(&bw, zr, f.kr, RUN_L, RUN_B);
			zr = 0;
			rice_put(&bw, z - 1, f.kv, lv, bv);
		}
		if (zr) rice_put(&bw, zr, f.kr, RUN_L, RUN_B);
	}
	if (bw.bit != f.bits || (bw.bit + 7) / 8 != total - WR_HDR) return DM_EINVAL;
	return (int) total;
}

// writes one residual's word into the page, and its predicted y into the history ring
typedef struct {
	uint64_t ring[64];
} wr_hist;

static void wr_step(
	uint8_t* page, const uint8_t* b, int w, int op, int pred, int lag, uint64_t mask, int j,
	uint64_t z, wr_hist* h
) {
	uint64_t p1 = j >= lag ? h->ring[(j - lag) & 63] : 0;
	uint64_t p2 = pred >= 2 && j >= 2 * lag ? h->ring[(j - 2 * lag) & 63] : 0;
	uint64_t p3 = pred == 3 && j >= 3 * lag ? h->ring[(j - 3 * lag) & 63] : 0;
	uint64_t pr = wr_predict(pred, p1, p2, p3, mask);
	uint64_t y = op ? ((z ^ pr) & mask) : ((wr_unzig(z, mask) + pr) & mask);
	h->ring[j & 63] = y;
	uint64_t v = y;
	if (b) {
		uint64_t bv = word_at(b, w, j);
		v = op ? (y ^ bv) : ((y + bv) & mask);
	}
	word_put(page, w, j, v);
}

static int wr_decode(const uint8_t* f, size_t n, const dm2_ctx* c, uint8_t* page) {
	if (n < WR_HDR) return DM_EINVAL;
	int wc = f[1] & 3, op = (f[1] >> 2) & 1, base = (f[1] >> 3) & 3, run = (f[1] >> 5) & 1;
	if (f[1] & 0xc0 || base > 2) return DM_EINVAL;
	int pred = f[2], lag = f[3], kr = f[4], kv = f[5];
	if (pred < 1 || pred > 4 || !wr_lag_ok(wc, lag)) return DM_EINVAL;
	if (kr > RICE_MAX || kv > KV_MAX) return DM_EINVAL;
	if (!run && kr) return DM_EINVAL;
	const uint8_t* b = wr_base(c, base);
	if (base && !b) return DM_EINVAL;

	int w = wr_width[wc];
	uint64_t mask = wr_mask(w);
	int lv, bv;
	wr_levels(w, &lv, &bv);
	int cnt = PAGE_BYTES / w;
	bitr r = {f + WR_HDR, n - WR_HDR, 0};
	wr_hist h;
	memset(&h, 0, sizeof h);
	if (!run) {
		for (int j = 0; j < cnt; j++) {
			uint64_t z = 0;
			if (rice_get(&r, kv, lv, bv, &z) || z > mask) return DM_EINVAL;
			wr_step(page, b, w, op, pred, lag, mask, j, z, &h);
		}
	}
	else {
		int j = 0;
		while (j < cnt) {
			uint64_t zr = 0;
			if (rice_get(&r, kr, RUN_L, RUN_B, &zr) || zr > (uint64_t) (cnt - j)) return DM_EINVAL;
			for (uint64_t t = 0; t < zr; t++, j++)
				wr_step(page, b, w, op, pred, lag, mask, j, 0, &h);
			if (j < cnt) {
				uint64_t v = 0;
				if (rice_get(&r, kv, lv, bv, &v) || v >= mask) return DM_EINVAL;
				wr_step(page, b, w, op, pred, lag, mask, j, v + 1, &h);
				j++;
			}
		}
	}
	return bits_done(&r);
}

// ---------------- SHUF and ZREF: zstd ----------------
// SHUF frame: [40][wc | delta<<4][zstd frame of the byte-plane shuffled page]. wc 1, 2, 3 is a
// width of 2, 4 or 8 bytes; with delta each plane holds differences to the byte before it.
// ZREF frame: [36][which][zstd frame of the page]; which 1 is the parent page as the zstd
// prefix, which 2 the module page. Both use zstd level 3, the lowest level that uses a prefix.

#define ZSTD_LEVEL 3

static void shuffle(const uint8_t* x, int w, int delta, uint8_t* o) {
	int n = PAGE_BYTES / w;
	for (int b = 0; b < w; b++) {
		uint8_t prev = 0;
		for (int j = 0; j < n; j++) {
			uint8_t v = x[j * w + b];
			o[b * n + j] = delta ? (uint8_t) (v - prev) : v;
			prev = v;
		}
	}
}

static void unshuffle(const uint8_t* o, int w, int delta, uint8_t* x) {
	int n = PAGE_BYTES / w;
	for (int b = 0; b < w; b++) {
		uint8_t prev = 0;
		for (int j = 0; j < n; j++) {
			uint8_t v = delta ? (uint8_t) (o[b * n + j] + prev) : o[b * n + j];
			x[j * w + b] = v;
			prev = v;
		}
	}
}

// one-shot calls: ZSTD_CCtx_refPrefix on a reused wasm context emitted frames its decoder rejected
static int zstd_put(
	ZSTD_CCtx* zc, const uint8_t* src, const uint8_t* pref, uint8_t* out, size_t cap
) {
	if (!zc) return DM_EINVAL;
	size_t z =
		pref ? ZSTD_compress_usingDict(zc, out, cap, src, PAGE_BYTES, pref, PAGE_BYTES, ZSTD_LEVEL)
			 : ZSTD_compressCCtx(zc, out, cap, src, PAGE_BYTES, ZSTD_LEVEL);
	return ZSTD_isError(z) ? DM_ELIMIT : (int) z;
}

// decodes a zstd frame that must hold exactly PAGE_BYTES bytes
static int zstd_get(
	ZSTD_DCtx* zd, const uint8_t* src, size_t n, const uint8_t* pref, uint8_t* out
) {
	if (!zd) return DM_EINVAL;
	size_t d = pref ? ZSTD_decompress_usingDict(zd, out, PAGE_BYTES, src, n, pref, PAGE_BYTES)
					: ZSTD_decompressDCtx(zd, out, PAGE_BYTES, src, n);
	return !ZSTD_isError(d) && d == (size_t) PAGE_BYTES ? DM_OK : DM_EINVAL;
}

static int shuf_run(
	const uint8_t* x, const dm2_cand* k, const dm2_ctx* c, uint8_t* out, size_t cap, int emit
) {
	int wc = k->width == 2 ? 1 : k->width == 4 ? 2 : k->width == 8 ? 3 : 0;
	if (!wc || k->op < 0 || k->op > 1) return DM_EINVAL;
	uint8_t t[PAGE_BYTES], tmp[PAGE_BYTES + 256];
	shuffle(x, k->width, k->op, t);
	if (emit && cap < 2) return DM_ELIMIT;
	int z = zstd_put(c->zc, t, NULL, emit ? out + 2 : tmp, emit ? cap - 2 : sizeof tmp);
	if (z < 0) return z;
	if (emit) {
		out[0] = DM2_SHUF;
		out[1] = (uint8_t) (wc | k->op << 4);
	}
	return 2 + z;
}

static int zref_run(
	const uint8_t* x, const dm2_cand* k, const dm2_ctx* c, uint8_t* out, size_t cap, int emit
) {
	const uint8_t* pref = k->ref == DM2_REF_MODULE   ? c->module
						  : k->ref == DM2_REF_PARENT ? c->parent
													 : NULL;
	if (!pref) return DM_EINVAL;
	uint8_t tmp[PAGE_BYTES + 256];
	if (emit && cap < 2) return DM_ELIMIT;
	int z = zstd_put(c->zc, x, pref, emit ? out + 2 : tmp, emit ? cap - 2 : sizeof tmp);
	if (z < 0) return z;
	if (emit) {
		out[0] = DM2_ZREF;
		out[1] = k->ref == DM2_REF_MODULE ? 2 : 1;
	}
	return 2 + z;
}

static int shuf_decode(const uint8_t* f, size_t n, const dm2_ctx* c, uint8_t* page) {
	if (n < 3 || (f[1] & 0xe0) || (f[1] & 15) < 1 || (f[1] & 15) > 3) return DM_EINVAL;
	int w = 1 << (f[1] & 15), delta = (f[1] >> 4) & 1;
	uint8_t t[PAGE_BYTES];
	if (zstd_get(c->zd, f + 2, n - 2, NULL, t)) return DM_EINVAL;
	unshuffle(t, w, delta, page);
	return DM_OK;
}

static int zref_decode(const uint8_t* f, size_t n, const dm2_ctx* c, uint8_t* page) {
	if (n < 3) return DM_EINVAL;
	const uint8_t* pref = f[1] == 2 ? c->module : f[1] == 1 ? c->parent : NULL;
	if (!pref) return DM_EINVAL;
	return zstd_get(c->zd, f + 2, n - 2, pref, page);
}

// ---------------- DM: displaced match ----------------
// frame: [37][varint ops], then per op [varint gap][varint len][varint zigzag(off) << 1 | src],
// then the body of an XR frame (no member id) for the bytes the ops leave. gap counts the bytes
// between the previous op and this one; src 0 copies from the parent space, 1 from the module
// space.

#define DM_STEP_CAP 128
#define DM_WINDOW 16
#define DM_MIN_LEN 32
#define DM_MIN_USEFUL 12 // changed bytes a copy must cover to be worth an op
#define DM_WORK_CAP (1u << 20)
#define DM_OFF_LIM ((int64_t) 1 << 30)

static size_t lv_len(uint32_t v) {
	size_t n = 1;
	for (; v >= 128; v >>= 7) n++;
	return n;
}

static size_t lv_put(uint8_t* out, uint32_t v) {
	size_t n = 0;
	for (; v >= 128; v >>= 7) out[n++] = (uint8_t) (0x80 | (v & 127));
	out[n++] = (uint8_t) v;
	return n;
}

// a minimal LEB128 value of at most five bytes that fits 32 bits
static int lv_get(const uint8_t* f, size_t n, size_t* i, uint32_t* v) {
	uint64_t x = 0;
	for (int t = 0; t < 5; t++) {
		if (*i >= n) return DM_EINVAL;
		uint8_t b = f[(*i)++];
		x |= (uint64_t) (b & 127) << (7 * t);
		if (b & 0x80) continue;
		if ((t > 0 && b == 0) || x > UINT32_MAX) return DM_EINVAL;
		*v = (uint32_t) x;
		return DM_OK;
	}
	return DM_EINVAL;
}

static uint32_t off_zz(int32_t o) {
	return o < 0 ? (uint32_t) (-(int64_t) o) * 2 - 1 : (uint32_t) o * 2;
}

static int64_t off_unzz(uint32_t z) {
	return (z & 1) ? -(int64_t) (z >> 1) - 1 : (int64_t) (z >> 1);
}

// the space an op names; 0 when the context has none
static int dm_space(const dm2_ctx* c, int which, dm2_space* s) {
	if (c->space[which].p) {
		*s = c->space[which];
		return 1;
	}
	const uint8_t* pg = which ? c->module : c->parent;
	if (!pg) return 0;
	s->p = pg;
	s->len = PAGE_BYTES;
	s->pos = 0;
	return 1;
}

// where a copy of len bytes at page offset dst with offset off starts in the space; 0 outside it
static int dm_start(const dm2_space* s, int dst, int len, int64_t off, int64_t* start) {
	if (off < -DM_OFF_LIM || off >= DM_OFF_LIM) return 0;
	int64_t a = (int64_t) s->pos + dst + off;
	*start = a;
	return a >= 0 && (uint64_t) a + (uint64_t) len <= (uint64_t) s->len;
}

static int dm_run(
	const uint8_t* x, const dm2_plan* pl, const dm2_ctx* c, uint8_t* out, size_t cap, int emit
) {
	if (!pl || pl->nops < 1 || pl->nops > DM2_MAX_OPS) return DM_EINVAL;
	xr_in in = {0, 0, NULL, 0};
	if (pl->ref == DM2_REF_MODULE && c->module) {
		in.ref = c->module;
		in.kind = XR_KIND_MODULE;
	}
	else if (pl->ref == DM2_REF_PARENT && c->parent) {
		in.ref = c->parent;
		in.kind = XR_KIND_PARENT;
	}
	else if (pl->ref == DM2_REF_CONST) {
		in.cv = pl->cv;
		in.kind = XR_KIND_CONST;
	}
	else {
		return DM_EINVAL;
	}

	uint8_t cover[PAGE_BYTES];
	memset(cover, 0, sizeof cover);
	size_t hl = 1 + lv_len((uint32_t) pl->nops);
	int prev_end = 0;
	for (int t = 0; t < pl->nops; t++) {
		const dm2_op* o = &pl->op[t];
		dm2_space s;
		int64_t start;
		if (o->src > 1 || !dm_space(c, o->src, &s)) return DM_EINVAL;
		if (o->len < 1 || o->dst < prev_end || o->dst + o->len > PAGE_BYTES) return DM_EINVAL;
		if (!dm_start(&s, o->dst, o->len, o->off, &start)) return DM_EINVAL;
		if (memcmp(x + o->dst, s.p + start, o->len)) return DM_EINVAL;
		memset(cover + o->dst, 1, o->len);
		hl += lv_len((uint32_t) (o->dst - prev_end)) + lv_len(o->len) +
			  lv_len(off_zz(o->off) << 1 | o->src);
		prev_end = o->dst + o->len;
	}
	for (int i = 0; i < PAGE_BYTES; i++)
		if (!cover[i] && x[i] != base_at(in.ref, in.cv, i)) in.k++;
	if (in.k > XR_MAX_EXCEPTIONS) return DM_ELIMIT;

	uint8_t body[PAGE_BYTES + 256];
	int xl = xr_run(x, &in, cover, body, sizeof body, emit);
	if (xl < 0) return xl;
	size_t total = hl + (size_t) xl - 1;
	if (!emit) return (int) total;
	if (total > cap) return DM_ELIMIT;

	size_t i = 0;
	out[i++] = DM2_DM;
	i += lv_put(out + i, (uint32_t) pl->nops);
	prev_end = 0;
	for (int t = 0; t < pl->nops; t++) {
		const dm2_op* o = &pl->op[t];
		i += lv_put(out + i, (uint32_t) (o->dst - prev_end));
		i += lv_put(out + i, o->len);
		i += lv_put(out + i, off_zz(o->off) << 1 | o->src);
		prev_end = o->dst + o->len;
	}
	if (i != hl) return DM_EINVAL;
	memcpy(out + hl, body + 1, (size_t) xl - 1);
	return (int) total;
}

static int dm_decode(const uint8_t* f, size_t n, const dm2_ctx* c, uint8_t* page) {
	size_t i = 1;
	uint32_t nops = 0, steps = 1, prev_end = 0;
	if (lv_get(f, n, &i, &nops) || nops < 1 || nops > DM2_MAX_OPS) return DM_EINVAL;
	uint8_t cover[PAGE_BYTES];
	memset(cover, 0, sizeof cover);
	const uint8_t* from[DM2_MAX_OPS];
	uint32_t at[DM2_MAX_OPS], len[DM2_MAX_OPS];
	for (uint32_t t = 0; t < nops; t++) {
		uint32_t gap = 0, l = 0, sv = 0;
		steps += 3;
		if (steps > DM_STEP_CAP) return DM_EINVAL;
		if (lv_get(f, n, &i, &gap) || lv_get(f, n, &i, &l) || lv_get(f, n, &i, &sv))
			return DM_EINVAL;
		if (l < 1 || l > PAGE_BYTES || gap > PAGE_BYTES) return DM_EINVAL;
		uint32_t dst = prev_end + gap;
		if (dst + l > PAGE_BYTES) return DM_EINVAL;
		dm2_space s;
		int64_t start;
		if (!dm_space(c, (int) (sv & 1), &s)) return DM_EINVAL;
		if (!dm_start(&s, (int) dst, (int) l, off_unzz(sv >> 1), &start)) return DM_EINVAL;
		from[t] = s.p + start;
		at[t] = dst;
		len[t] = l;
		memset(cover + dst, 1, l);
		prev_end = dst + l;
	}
	int rc = xr_decode_body(f + i, n - i, c, page, cover);
	if (rc) return rc;
	for (uint32_t t = 0; t < nops; t++) memmove(page + at[t], from[t], len[t]);
	return DM_OK;
}

#ifndef DERIVED_DECODE_ONLY

static dm2_stats dm_stats;

const dm2_stats* dm2_stats_get(void) {
	return &dm_stats;
}

void dm2_stats_reset(void) {
	memset(&dm_stats, 0, sizeof dm_stats);
}

__attribute__((weak)) void* dm2_alloc(size_t n) {
	return malloc(n);
}

__attribute__((weak)) void dm2_free(void* p) {
	free(p);
}

// a 16-byte window of every source at 8-byte steps, in buckets of at most DM2_BUCKET_CAP
typedef struct {
	uint32_t* start; // nb + 1 offsets into ent
	uint32_t* ent;   // space << 31 | offset
	uint32_t mask;
	size_t bytes;
	void* block;
} dm_index;

static uint32_t dm_hash(const uint8_t* p) {
	uint64_t a, b;
	__builtin_memcpy(&a, p, 8);
	__builtin_memcpy(&b, p + 8, 8);
	uint64_t h =
		(a * 0x9E3779B97F4A7C15ull) ^ ((b + 0x632BE59BD9B4E019ull) * 0xC2B2AE3D27D4EB4Full);
	h ^= h >> 31;
	h *= 0x94D049BB133111EBull;
	h ^= h >> 29;
	return (uint32_t) h;
}

// DM_ENOTSUP when there is nothing to index or the index would pass DM2_INDEX_MAX or not allocate
static int dm_index_build(const dm2_space sp[2], dm_index* ix) {
	size_t nwin = 0;
	for (int s = 0; s < 2; s++) {
		if (!sp[s].p || sp[s].len < DM_WINDOW) continue;
		if (sp[s].len >= ((size_t) 1 << 31)) {
			dm_stats.skipped++;
			return DM_ENOTSUP;
		}
		nwin += (sp[s].len - DM_WINDOW) / 8 + 1;
	}
	if (!nwin) return DM_ENOTSUP;
	size_t nb = 16;
	while (nb < nwin / 4 && nb < ((size_t) 1 << 22)) nb <<= 1;
	size_t bytes = 4 * (2 * nb + 1) + 4 * nwin;
	void* block = bytes > DM2_INDEX_MAX ? NULL : dm2_alloc(bytes);
	if (!block) {
		dm_stats.skipped++;
		return DM_ENOTSUP;
	}
	dm_stats.builds++;
	dm_stats.live += bytes;
	if (bytes > dm_stats.scratch) dm_stats.scratch = bytes;
	ix->block = block;
	ix->bytes = bytes;
	ix->mask = (uint32_t) (nb - 1);
	ix->start = (uint32_t*) block;
	uint32_t* fill = ix->start + nb + 1;
	ix->ent = fill + nb;
	memset(block, 0, 4 * (2 * nb + 1));
	for (int s = 0; s < 2; s++) {
		if (!sp[s].p) continue;
		for (size_t o = 0; o + DM_WINDOW <= sp[s].len; o += 8) {
			uint32_t h = dm_hash(sp[s].p + o) & ix->mask;
			if (ix->start[h + 1] < DM2_BUCKET_CAP)
				ix->start[h + 1]++;
			else
				dm_stats.capped++;
		}
	}
	for (size_t h = 0; h < nb; h++) ix->start[h + 1] += ix->start[h];
	for (int s = 0; s < 2; s++) {
		if (!sp[s].p) continue;
		for (size_t o = 0; o + DM_WINDOW <= sp[s].len; o += 8) {
			uint32_t h = dm_hash(sp[s].p + o) & ix->mask;
			if (fill[h] < ix->start[h + 1] - ix->start[h])
				ix->ent[ix->start[h] + fill[h]++] = ((uint32_t) s << 31) | (uint32_t) o;
		}
	}
	return DM_OK;
}

static void dm_index_free(dm_index* ix) {
	dm2_free(ix->block);
	dm_stats.live -= ix->bytes;
}

typedef struct {
	const uint8_t* base; // page the changed bytes are counted against, or NULL for the constant
	uint8_t cv;
} dm_base;

static int dm_same(const uint8_t* x, const dm_base* b, int i) {
	if (b->base) return !memcmp(x + i, b->base + i, DM_WINDOW);
	for (int t = 0; t < DM_WINDOW; t++)
		if (x[i + t] != b->cv) return 0;
	return 1;
}

// greedy scan: at each position the bucket's verified match that covers the most changed bytes,
// extended back to the previous op; kept when it spans DM_MIN_LEN bytes and covers DM_MIN_USEFUL
// changed ones, which also drops a copy of the base bytes from the same offset. Returns the ops
// found, at most 2 * the cap.
static int dm_scan(
	const uint8_t* x, const dm2_space sp[2], const dm_index* ix, const dm_base* b, dm2_op* ops,
	int* useful
) {
	int n = 0, i = 0, prev_end = 0;
	uint32_t work = 0;
	while (i + DM_WINDOW <= PAGE_BYTES && n < 2 * DM2_MAX_OPS && work < DM_WORK_CAP) {
		if (dm_same(x, b, i)) {
			i++;
			continue;
		}
		uint32_t h = dm_hash(x + i) & ix->mask;
		int best_len = 0, best_use = 0, best_src = 0;
		int64_t best_at = 0;
		for (uint32_t e = ix->start[h]; e < ix->start[h + 1]; e++) {
			int s = (int) (ix->ent[e] >> 31);
			int64_t at = ix->ent[e] & 0x7fffffff;
			const uint8_t* src = sp[s].p + at;
			if (memcmp(x + i, src, DM_WINDOW)) continue;
			size_t room = sp[s].len - (size_t) at;
			size_t max = room < (size_t) (PAGE_BYTES - i) ? room : (size_t) (PAGE_BYTES - i);
			size_t t = 0;
			int use = 0;
			while (t < max && x[i + t] == src[t]) {
				use += x[i + t] != (b->base ? b->base[i + t] : b->cv);
				t++;
			}
			work += (uint32_t) t;
			if (use > best_use || (use == best_use && (int) t > best_len)) {
				best_use = use;
				best_len = (int) t;
				best_src = s;
				best_at = at;
			}
		}
		if (best_len == 0) {
			i++;
			continue;
		}
		int back = 0;
		const uint8_t* src = sp[best_src].p;
		while (i - back > prev_end && best_at - back > 0 &&
			   x[i - back - 1] == src[best_at - back - 1]) {
			back++;
			best_use += x[i - back] != (b->base ? b->base[i - back] : b->cv);
		}
		work += (uint32_t) back;
		if (best_len + back < DM_MIN_LEN || best_use < DM_MIN_USEFUL) {
			i++;
			continue;
		}
		ops[n].dst = (uint16_t) (i - back);
		ops[n].len = (uint16_t) (best_len + back);
		ops[n].off =
			(int32_t) (best_at - back - (int64_t) (sp[best_src].pos + (size_t) (i - back)));
		ops[n].src = (uint8_t) best_src;
		useful[n++] = best_use;
		i += best_len;
		prev_end = i;
	}
	return n;
}

int dm2_pick_dm(const uint8_t* page, const dm2_ctx* c, dm2_plan* out) {
	if (!page || !c || !out) return DM_EINVAL;
	dm2_space sp[2];
	for (int s = 0; s < 2; s++)
		if (!dm_space(c, s, &sp[s])) sp[s] = (dm2_space){NULL, 0, 0};
	if (!sp[0].p && !sp[1].p) return DM_ENOTSUP;

	int cnt[256] = {0};
	for (int i = 0; i < PAGE_BYTES; i++) cnt[page[i]]++;
	int mode = 0;
	for (int v = 1; v < 256; v++)
		if (cnt[v] > cnt[mode]) mode = v;
	dm_base b = {c->parent ? c->parent : c->module, (uint8_t) mode};
	int changed = 0;
	for (int i = 0; i < PAGE_BYTES; i++) changed += page[i] != (b.base ? b.base[i] : b.cv);
	if (changed < DM_MIN_USEFUL) return DM_ENOTSUP;

	dm_index ix;
	int rc = dm_index_build(sp, &ix);
	if (rc) return rc;
	dm2_op ops[2 * DM2_MAX_OPS];
	int useful[2 * DM2_MAX_OPS];
	int n = dm_scan(page, sp, &ix, &b, ops, useful);
	dm_index_free(&ix);
	if (n == 0) return DM_ENOTSUP;

	// over the cap, drop the copies that cover the fewest changed bytes
	while (n > DM2_MAX_OPS) {
		int drop = 0;
		for (int t = 1; t < n; t++)
			if (useful[t] < useful[drop]) drop = t;
		for (int t = drop; t + 1 < n; t++) {
			ops[t] = ops[t + 1];
			useful[t] = useful[t + 1];
		}
		n--;
	}
	out->nops = n;
	memcpy(out->op, ops, (size_t) n * sizeof ops[0]);
	out->cv = (uint8_t) mode;

	int best = INT32_MAX;
	static const int refs[3] = {DM2_REF_PARENT, DM2_REF_MODULE, DM2_REF_CONST};
	int best_ref = 0;
	for (int r = 0; r < 3; r++) {
		out->ref = refs[r];
		int cost = dm_run(page, out, c, NULL, 0, 0);
		if (cost > 0 && cost < best) {
			best = cost;
			best_ref = refs[r];
		}
	}
	if (!best_ref) return DM_ENOTSUP;
	out->ref = best_ref;
	return DM_OK;
}

#endif

// ---------------- dispatch ----------------

static int run(
	const dm2_cand* k, const uint8_t* page, const dm2_ctx* c, uint8_t* out, size_t cap, int emit
) {
	if (!k || !page || !c) return DM_EINVAL;
	switch (k->member) {
		case DM2_XR: {
			xr_in in = {0, 0, NULL, 0};
			if (k->ref == DM2_REF_MODULE) {
				if (!c->module) return DM_EINVAL;
				in.ref = c->module;
				in.kind = XR_KIND_MODULE;
			}
			else if (k->ref == DM2_REF_PARENT) {
				if (!c->parent) return DM_EINVAL;
				in.ref = c->parent;
				in.kind = XR_KIND_PARENT;
			}
			else if (k->ref == DM2_REF_CONST) {
				in.cv = k->cv;
				in.kind = XR_KIND_CONST;
			}
			else {
				return DM_EINVAL;
			}
			int exc = 0;
			for (int i = 0; i < PAGE_BYTES; i++)
				if (page[i] != base_at(in.ref, in.cv, i)) exc++;
			in.k = exc;
			if (in.k > XR_MAX_EXCEPTIONS) return DM_ELIMIT;
			return xr_run(page, &in, NULL, out, cap, emit);
		}
		case DM2_DM: return dm_run(page, k->plan, c, out, cap, emit);
		case DM2_WR:
			if (wc_of(k->width) < 0) return DM_EINVAL;
			return wr_run(page, k, c, out, cap, emit);
		case DM2_SHUF: return shuf_run(page, k, c, out, cap, emit);
		case DM2_ZREF: return zref_run(page, k, c, out, cap, emit);
		default: return DM_EINVAL;
	}
}

#ifndef DERIVED_DECODE_ONLY
int dm2_cost(const dm2_cand* k, const uint8_t* page, const dm2_ctx* c) {
	return run(k, page, c, NULL, 0, 0);
}

int dm2_encode(const dm2_cand* k, const uint8_t* page, const dm2_ctx* c, uint8_t* out, size_t cap) {
	int n = run(k, page, c, out, cap, 1);
	if (n <= 0) return n;
	uint8_t verify[PAGE_BYTES];
	if (dm2_decode(out, (size_t) n, c, verify) || memcmp(verify, page, PAGE_BYTES))
		return DM_EINVAL;
	return n;
}

#endif

int dm2_decode(const uint8_t* enc, size_t n, const dm2_ctx* c, uint8_t* page) {
	if (!enc || !c || !page || n == 0) return DM_EINVAL;
	switch (enc[0]) {
		case DM2_XR: return xr_decode(enc, n, c, page);
		case DM2_WR: return wr_decode(enc, n, c, page);
		case DM2_SHUF: return shuf_decode(enc, n, c, page);
		case DM2_ZREF: return zref_decode(enc, n, c, page);
		case DM2_DM: return dm_decode(enc, n, c, page);
		default: return DM_EINVAL;
	}
}
