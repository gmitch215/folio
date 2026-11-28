#include "p4zend.h"

#include "../../vendor/cjson/cJSON.h"
#include "engine.h"
#include "stage.h"
#include "util.h"
#include "zdict.h"
#include "zstd.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZLVL 19
#define LDM_WINDOW_LOG 27
// dictionary variant: samples per image and stream, and the dictionary size per stream
#define DZ_CHUNK 256
#define DZ_PER_IMAGE 256
#define DZ_PAGES 64
#define DZ_CAP (64u << 10)

// #region bytes

typedef struct {
	uint8_t* p;
	size_t n, cap;
} bytes;

static int app(bytes* b, const void* s, size_t n) {
	if (b->n + n > b->cap) {
		size_t cap = b->cap ? b->cap : 4096;
		while (cap < b->n + n) cap *= 2;
		uint8_t* q = realloc(b->p, cap);
		if (!q) return 1;
		b->p = q;
		b->cap = cap;
	}
	if (n) memcpy(b->p + b->n, s, n);
	b->n += n;
	return 0;
}

static int var_put(bytes* b, uint64_t v) {
	uint8_t t[10];
	int k = 0;
	do {
		uint8_t c = v & 0x7f;
		v >>= 7;
		t[k++] = v ? (uint8_t) (c | 0x80) : c;
	} while (v);
	return app(b, t, (size_t) k);
}

static int var_get(const uint8_t** p, const uint8_t* e, uint64_t* v) {
	uint64_t r = 0;
	for (int sh = 0; sh < 64; sh += 7) {
		if (*p >= e) return 1;
		uint8_t c = *(*p)++;
		r |= (uint64_t) (c & 0x7f) << sh;
		if (!(c & 0x80)) {
			*v = r;
			return 0;
		}
	}
	return 1;
}

static uint64_t le(const uint8_t* p, int n) {
	uint64_t v = 0;
	for (int i = 0; i < n; i++) v |= (uint64_t) p[i] << (8 * i);
	return v;
}

// appends the low n bytes of v; wasm32 addresses and spans fit in 4
static int le_put(bytes* b, uint64_t v, int n) {
	uint8_t t[8];
	for (int i = 0; i < n; i++) t[i] = (uint8_t) (v >> (8 * i));
	return app(b, t, (size_t) n);
}

// #endregion

// #region classes and fields

enum
{
	F_STR,
	F_ARR,
	F_BKT,
	F_ZV,
	F_HASH,
	F_RES,
	F_NC
};

static const char* const CLS_NAME[F_NC] = {"zend_string",  "zend_array", "bucket",
										   "packed_zvals", "hash_index", "unclaimed"};

// bytes per entry; 0 is one variable-size entry (a string)
static const uint32_t CLS_STRIDE[F_NC] = {0, P4_ARR_SIZE, P4_BKT_SIZE, P4_ZVAL_SIZE, 4, 0};

typedef struct {
	uint8_t cls;
	const char* name;
	uint32_t off, w; // w 0: the rest of the entry
} fdef;

static const fdef FD[] = {
	{F_STR, "refcount", P4_REF_REFCOUNT, 4},
	{F_STR, "type_info", P4_REF_TYPE_INFO, 4},
	{F_STR, "h", P4_STR_H, 8},
	{F_STR, "len", P4_STR_LEN, 4},
	{F_STR, "val", P4_STR_VAL, 0},
	{F_ARR, "refcount", P4_REF_REFCOUNT, 4},
	{F_ARR, "type_info", P4_REF_TYPE_INFO, 4},
	{F_ARR, "flags", P4_ARR_FLAGS, 4},
	{F_ARR, "mask", P4_ARR_MASK, 4},
	{F_ARR, "data", P4_ARR_DATA, 4},
	{F_ARR, "used", P4_ARR_NUSED, 4},
	{F_ARR, "nelem", P4_ARR_NELEM, 4},
	{F_ARR, "tsize", P4_ARR_TSIZE, 4},
	{F_ARR, "iptr", P4_ARR_IPTR, 4},
	{F_ARR, "pad", 36, 4},
	{F_ARR, "nextfree", P4_ARR_NEXTFREE, 8},
	{F_ARR, "dtor", 48, 4},
	{F_ARR, "pad2", 52, 4},
	{F_BKT, "value", 0, 8},
	{F_BKT, "type_info", P4_ZVAL_TYPE, 4},
	{F_BKT, "next", P4_ZVAL_NEXT, 4},
	{F_BKT, "h", P4_BKT_H, 8},
	{F_BKT, "key", P4_BKT_KEY, 4},
	{F_BKT, "pad", 28, 4},
	{F_ZV, "value", 0, 8},
	{F_ZV, "type_info", P4_ZVAL_TYPE, 4},
	{F_ZV, "next", P4_ZVAL_NEXT, 4},
	{F_HASH, "slots", 0, 4},
};
#define NFD ((int) (sizeof FD / sizeof FD[0]))
#define FD_STR_H 2
#define FD_BKT_H 21
#define FD_BKT_KEY 22
#define FD_HASH 27

typedef struct {
	uint64_t addr, span, used;
	uint8_t cls, mixed;
} obj;

typedef struct {
	obj* v;
	size_t n, cap;
} objv;

typedef struct {
	uint64_t (*b)[2];
	size_t n;
} live_t;

// #endregion

// #region collection

static int live_in(const live_t* L, uint64_t a, uint64_t b) {
	size_t lo = 0, hi = L->n;
	while (lo < hi) {
		size_t mid = (lo + hi) / 2;
		if (L->b[mid][0] <= a)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo == 0 || a >= b) return 0;
	return b <= L->b[lo - 1][1];
}

// the span is inside one live block and no earlier object claimed a byte of it
static int fits(const p4_img* I, const live_t* L, uint64_t a, uint64_t b) {
	if (a >= b || b > I->size || !live_in(L, a, b)) return 0;
	for (uint64_t i = a; i < b; i++)
		if (I->cls[i]) return 0;
	return 1;
}

static int push(
	p4_img* I, objv* ov, uint8_t cls, uint8_t mixed, uint64_t addr, uint64_t span, uint64_t used
) {
	if (ov->n == ov->cap) {
		size_t cap = ov->cap ? ov->cap * 2 : 1024;
		obj* q = realloc(ov->v, cap * sizeof *q);
		if (!q) return 1;
		ov->v = q;
		ov->cap = cap;
	}
	ov->v[ov->n++] = (obj){.addr = addr, .span = span, .used = used, .cls = cls, .mixed = mixed};
	memset(I->cls + addr, cls + 1, span);
	return 0;
}

// tables first, as the census does; a table is taken whole or not at all
static int collect(p4_img* I, const live_t* L, objv* ov) {
	for (uint64_t p = I->base; p + P4_ARR_SIZE <= I->size; p += 8) {
		if (!live_in(L, p, p + P4_ARR_SIZE) || I->cls[p]) continue;
		p4_arr a;
		if (!p4_arr_at(I, p, &a)) continue;
		uint64_t used = p4_rd(I, p + P4_ARR_NUSED, 4), n = a.n, d = a.data;
		int ok = fits(I, L, p, p + P4_ARR_SIZE);
		if (ok && a.kind == 1) ok = fits(I, L, d - 8, d) && fits(I, L, d, d + P4_ZVAL_SIZE * n);
		if (ok && a.kind == 2) ok = fits(I, L, d - 8 * n, d) && fits(I, L, d, d + P4_BKT_SIZE * n);
		if (!ok) continue;
		if (push(I, ov, F_ARR, 0, p, P4_ARR_SIZE, 0)) return 1;
		if (a.kind == 1) {
			if (push(I, ov, F_HASH, 0, d - 8, 8, 0) || push(I, ov, F_ZV, 0, d, P4_ZVAL_SIZE * n, 0))
				return 1;
		}
		else if (a.kind == 2) {
			if (push(I, ov, F_HASH, 1, d - 8 * n, 8 * n, used) ||
				push(I, ov, F_BKT, 0, d, P4_BKT_SIZE * n, 0))
				return 1;
		}
	}
	for (uint64_t p = I->base; p + P4_STR_VAL + 1 <= I->size; p += 8) {
		if (!live_in(L, p, p + P4_STR_VAL + 1) || I->cls[p]) continue;
		uint64_t n, h;
		if (!p4_str(I, p, &n, &h, NULL)) continue;
		uint64_t span = (P4_STR_VAL + n + 1 + 7) & ~7ULL;
		if (!fits(I, L, p, p + span)) continue;
		if (push(I, ov, F_STR, 0, p, span, 0)) return 1;
	}
	return 0;
}

static int cmp_obj(const void* a, const void* b) {
	const obj *x = a, *y = b;
	return (x->addr > y->addr) - (x->addr < y->addr);
}

// copies the live bytes [a, b) of m into dst, which the caller zeroed
static void copy_range(const dm_mem* m, uint64_t a, uint64_t b, uint8_t* dst) {
	while (a < b) {
		uint64_t off = a % DM_PAGE, n = DM_PAGE - off;
		if (n > b - a) n = b - a;
		const uint8_t* pg = dm_mem_page(m, (uint32_t) (a / DM_PAGE));
		if (pg) memcpy(dst + a, pg + off, n);
		a += n;
	}
}

// #endregion

// #region streams

typedef struct {
	bytes raw;
	uint8_t *z, *dec;
	size_t zn;
	const uint8_t* dict; // owned by the dctx
	size_t dn;
} strm;

static const uint8_t EMPTY[1] = {0};

static int zpack(ZSTD_CCtx* cc, strm* s) {
	size_t bound = ZSTD_compressBound(s->raw.n);
	s->z = malloc(bound);
	if (!s->z) return 1;
	const uint8_t* src = s->raw.n ? s->raw.p : EMPTY;
	size_t c = s->dn ? ZSTD_compress_usingDict(cc, s->z, bound, src, s->raw.n, s->dict, s->dn, ZLVL)
					 : ZSTD_compressCCtx(cc, s->z, bound, src, s->raw.n, ZLVL);
	if (ZSTD_isError(c)) return 1;
	s->zn = c;
	return 0;
}

// decompresses s into s->dec and checks it against the raw bytes
static int zcheck(strm* s) {
	s->dec = malloc(s->raw.n ? s->raw.n : 1);
	if (!s->dec) return 1;
	size_t r;
	if (s->dn) {
		ZSTD_DCtx* dc = ZSTD_createDCtx();
		if (!dc) return 1;
		r = ZSTD_decompress_usingDict(dc, s->dec, s->raw.n, s->z, s->zn, s->dict, s->dn);
		ZSTD_freeDCtx(dc);
	}
	else
		r = ZSTD_decompress(s->dec, s->raw.n, s->z, s->zn);
	if (ZSTD_isError(r) || r != s->raw.n) return 1;
	return (s->raw.n && memcmp(s->dec, s->raw.p, s->raw.n)) ? 1 : 0;
}

static void strm_free(strm* s) {
	free(s->raw.p);
	free(s->z);
	free(s->dec);
	memset(s, 0, sizeof *s);
}

// the baseline's coder on one stream: zstd-19, long-distance matching, windowLog 27, optional
// dictionary; 0 when the frame decodes back to src
static int ldm_code(const uint8_t* src, size_t n, const uint8_t* dict, size_t dn, uint64_t* out) {
	int rc = 1;
	*out = 0;
	size_t bound = ZSTD_compressBound(n);
	uint8_t *z = malloc(bound), *dec = malloc(n ? n : 1);
	ZSTD_CCtx* c = ZSTD_createCCtx();
	ZSTD_DCtx* d = ZSTD_createDCtx();
	if (!z || !dec || !c || !d) goto out;
	ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, ZLVL);
	ZSTD_CCtx_setParameter(c, ZSTD_c_enableLongDistanceMatching, 1);
	ZSTD_CCtx_setParameter(c, ZSTD_c_windowLog, LDM_WINDOW_LOG);
	if (dn) ZSTD_CCtx_loadDictionary(c, dict, dn);
	size_t zn = ZSTD_compress2(c, z, bound, src, n);
	if (ZSTD_isError(zn)) goto out;
	size_t r = dn ? ZSTD_decompress_usingDict(d, dec, n, z, zn, dict, dn)
				  : ZSTD_decompressDCtx(d, dec, n, z, zn);
	if (ZSTD_isError(r) || r != n || (n && memcmp(dec, src, n))) goto out;
	*out = zn;
	rc = 0;
out:
	free(z);
	free(dec);
	ZSTD_freeCCtx(c);
	ZSTD_freeDCtx(d);
	return rc;
}

// #region dictionaries

// the dictionary variant: one dictionary per field stream and one for the byte baseline, trained
// on the train images only
typedef struct {
	int train;
	bytes samp[NFD], bsamp;
	size_t ns[NFD], nbs;
	uint8_t *dict[NFD], *bdict;
	size_t dn[NFD], bdn;
} dctx;

// appends up to max evenly spaced chunks of n bytes from p
static int take(bytes* s, size_t* cnt, const uint8_t* p, size_t n, size_t chunk, size_t max) {
	size_t k = n / chunk, step = k > max ? k / max : 1;
	for (size_t i = 0; i < k; i += step, (*cnt)++)
		if (app(s, p + i * chunk, chunk)) return 1;
	return 0;
}

// appends up to max evenly spaced live pages of the copied image
static int take_pages(
	bytes* s, size_t* cnt, const uint8_t* view, const uint8_t* pl, uint64_t npg, size_t max
) {
	uint64_t live = 0, k = 0;
	for (uint64_t pg = 0; pg < npg; pg++) live += pl[pg];
	uint64_t step = live > max ? live / max : 1;
	for (uint64_t pg = 0; pg < npg; pg++) {
		if (!pl[pg]) continue;
		if (k++ % step == 0) {
			if (app(s, view + pg * DM_PAGE, DM_PAGE)) return 1;
			(*cnt)++;
		}
	}
	return 0;
}

// a zero-size dictionary means the training failed, and that stream is coded without one
static int train_one(const bytes* s, size_t cnt, size_t chunk, uint8_t** d, size_t* dn) {
	*d = NULL;
	*dn = 0;
	if (!cnt) return 0;
	size_t* sz = malloc(cnt * sizeof *sz);
	uint8_t* dict = malloc(DZ_CAP);
	if (!sz || !dict) {
		free(sz);
		free(dict);
		return 1;
	}
	for (size_t i = 0; i < cnt; i++) sz[i] = chunk;
	size_t r = ZDICT_trainFromBuffer(dict, DZ_CAP, s->p, sz, (unsigned) cnt);
	free(sz);
	if (ZDICT_isError(r))
		free(dict);
	else {
		*d = dict;
		*dn = r;
	}
	return 0;
}

static int dict_train_all(dctx* X) {
	for (int f = 0; f < NFD; f++)
		if (train_one(&X->samp[f], X->ns[f], DZ_CHUNK, &X->dict[f], &X->dn[f])) return 1;
	return train_one(&X->bsamp, X->nbs, DM_PAGE, &X->bdict, &X->bdn);
}

static void dctx_free(dctx* X) {
	for (int f = 0; f < NFD; f++) {
		free(X->samp[f].p);
		free(X->dict[f]);
	}
	free(X->bsamp.p);
	free(X->bdict);
	memset(X, 0, sizeof *X);
}

// #endregion

// decodes the layout and the field streams back to the live bytes; 1 on any mismatch
static int rebuild_live(
	const strm* bm, const strm* om, const strm* fs, const strm* res, const strm* ao
) {
	const uint8_t *p = bm->dec, *e = bm->dec + bm->raw.n;
	uint64_t nb = 0, prev = 0, top = 0, gap, len, no;
	if (var_get(&p, e, &nb)) return 1;
	live_t L = {calloc(nb ? nb : 1, sizeof *L.b), nb};
	if (!L.b) return 1;
	int rc = 1;
	uint64_t* cur = calloc(NFD, sizeof *cur);
	uint8_t *rec = NULL, *cov = NULL;
	for (uint64_t i = 0; i < nb; i++) {
		if (var_get(&p, e, &gap) || var_get(&p, e, &len)) goto out;
		L.b[i][0] = prev + gap;
		L.b[i][1] = prev + gap + len;
		prev = L.b[i][1];
	}
	if (p != e) goto out;
	top = prev;
	rec = calloc(top ? top : 1, 1);
	cov = calloc(top ? top : 1, 1);
	if (!cur || !rec || !cov) goto out;
	p = om->dec;
	e = om->dec + om->raw.n;
	if (var_get(&p, e, &no)) goto out;
	prev = 0;
	for (uint64_t k = 0; k < no; k++) {
		if (p >= e) goto out;
		uint8_t c = *p++;
		uint64_t addr, span;
		if (var_get(&p, e, &gap) || var_get(&p, e, &span)) goto out;
		uint8_t cls = c & 15;
		if (cls >= F_RES) goto out;
		addr = prev + gap;
		prev = addr + span;
		if (prev > top) goto out;
		uint32_t st = CLS_STRIDE[cls];
		if (st && span % st) goto out;
		uint64_t ne = st ? span / st : 1;
		for (int f = 0; f < NFD; f++) {
			if (FD[f].cls != cls) continue;
			for (uint64_t en = 0; en < ne; en++) {
				uint64_t a = addr + en * st + FD[f].off;
				uint64_t w = FD[f].w ? FD[f].w : span - FD[f].off;
				if (cur[f] + w > fs[f].raw.n) goto out;
				memcpy(rec + a, fs[f].dec + cur[f], w);
				memset(cov + a, 1, w);
				cur[f] += w;
			}
		}
	}
	size_t rp = 0;
	for (uint64_t i = 0; i < nb; i++)
		for (uint64_t a = L.b[i][0]; a < L.b[i][1]; a++)
			if (!cov[a]) {
				if (rp >= res->raw.n) goto out;
				rec[a] = res->dec[rp++];
			}
	if (rp != res->raw.n) goto out;
	for (int f = 0; f < NFD; f++)
		if (cur[f] != fs[f].raw.n) goto out;
	size_t ap = 0;
	for (uint64_t i = 0; i < nb; i++)
		for (uint64_t a = L.b[i][0]; a < L.b[i][1]; a++, ap++)
			if (ap >= ao->raw.n || rec[a] != ao->dec[ap]) goto out;
	rc = ap == ao->raw.n ? 0 : 1;
out:
	free(L.b);
	free(cur);
	free(rec);
	free(cov);
	return rc;
}

// #endregion

// #region analysis

typedef struct {
	uint64_t live, nblk, nobj[F_NC], cls_raw[F_NC], cls_ao_z[F_NC], cls_tr_z[F_NC];
	uint64_t fld_raw[NFD], fld_z[NFD];
	uint64_t om_raw, om_z, bm_raw, bm_z, ao_z, b1, b2, res_z;
	uint64_t payload_z, desc_raw, desc_z, addr_z, omf_raw, omf_z, bmf_raw, bmf_z, a4_total;
	uint64_t res_ldm_z, a5_total;
	int res_ldm_ok;
	uint64_t transposed, ao_class, ao_global;
	uint64_t str_hashed, str_match, bkt_keyed, bkt_match, slots, slots_exact;
	uint64_t d_flags_z, d_bkt_z, d_hash_z, d_used_z, derived;
	int roundtrip, accounting;
} fres;

// zend_hash_rehash over the buckets at d (the live view), in the wasm32 slot layout
static void rebuild_slots(const uint8_t* v, uint64_t d, uint64_t n, uint64_t used, uint32_t* slot) {
	for (uint64_t k = 0; k < 2 * n; k++) slot[k] = 0xffffffffu;
	uint32_t mask = 0u - (uint32_t) (2 * n);
	for (uint64_t i = 0; i < used; i++) {
		const uint8_t* e = v + d + i * P4_BKT_SIZE;
		if (!e[P4_ZVAL_TYPE]) continue;
		int32_t ni = (int32_t) ((uint32_t) le(e + P4_BKT_H, 8) | mask);
		slot[(uint64_t) ((int64_t) ni + (int64_t) (2 * n))] = (uint32_t) (P4_BKT_SIZE * i);
	}
}

static void derive_fields(
	p4_img* I, const uint8_t* v, const objv* ov, strm* dfl, strm* dbh, strm* dhx, strm* dused,
	fres* R
) {
	for (size_t k = 0; k < ov->n; k++) {
		const obj* o = &ov->v[k];
		if (o->cls == F_STR) {
			uint64_t n = le(v + o->addr + P4_STR_LEN, 4), h = le(v + o->addr + P4_STR_H, 8);
			uint8_t hashed = h != 0;
			app(&dfl->raw, &hashed, 1);
			R->str_hashed += hashed;
			if (hashed && dm_p4_str_hash(v + o->addr + P4_STR_VAL, n, I->signed_char) == h)
				R->str_match++;
		}
		else if (o->cls == F_BKT) {
			for (uint64_t en = 0; en < o->span / P4_BKT_SIZE; en++) {
				const uint8_t* e = v + o->addr + en * P4_BKT_SIZE;
				uint64_t key = le(e + P4_BKT_KEY, 4), h = le(e + P4_BKT_H, 8), kl, kh;
				int derivable = e[P4_ZVAL_TYPE] && key && p4_str(I, key, &kl, &kh, NULL) && kh == h;
				if (e[P4_ZVAL_TYPE] && key) R->bkt_keyed++;
				if (derivable) {
					R->bkt_match++;
					continue;
				}
				app(&dbh->raw, &h, 8);
			}
		}
		else if (o->cls == F_HASH) {
			uint64_t n = o->span / 8;
			if (!o->mixed) {
				app(&dhx->raw, v + o->addr, o->span);
				continue;
			}
			uint32_t* slot = malloc(2 * n * sizeof *slot);
			if (!slot) continue;
			rebuild_slots(v, o->addr + o->span, n, o->used, slot);
			for (uint64_t s = 0; s < 2 * n; s++) {
				uint32_t word = (uint32_t) le(v + o->addr + 4 * s, 4) ^ slot[s];
				uint8_t b[4] = {
					(uint8_t) word, (uint8_t) (word >> 8), (uint8_t) (word >> 16),
					(uint8_t) (word >> 24)
				};
				app(&dhx->raw, b, 4);
				R->slots++;
				R->slots_exact += word == 0;
			}
			free(slot);
			var_put(&dused->raw, o->used);
		}
	}
}

// X is NULL for the plain variant; with X->train the call only collects training samples
static int analyze(p4_img* I, const live_t* L, fres* R, dctx* X) {
	int rc = 1;
	objv ov = {0};
	strm fs[NFD] = {0}, res = {0}, om = {0}, bm = {0}, ao = {0}, cao[F_NC] = {0};
	strm dfl = {0}, dbh = {0}, dhx = {0}, dused = {0};
	strm omd = {0}, oma = {0}, omf = {0}, bmf = {0};
	uint64_t npg = I->size / DM_PAGE;
	uint8_t* view = calloc(I->size ? I->size : 1, 1);
	uint8_t* pl = calloc(npg ? npg : 1, 1);
	ZSTD_CCtx* cc = ZSTD_createCCtx();
	if (!view || !pl || !cc) goto out;
	for (size_t i = 0; i < L->n; i++) {
		copy_range(I->m, L->b[i][0], L->b[i][1], view);
		R->live += L->b[i][1] - L->b[i][0];
		for (uint64_t pg = L->b[i][0] / DM_PAGE; pg <= (L->b[i][1] - 1) / DM_PAGE; pg++) pl[pg] = 1;
	}
	R->nblk = L->n;
	if (collect(I, L, &ov)) goto out;
	qsort(ov.v, ov.n, sizeof *ov.v, cmp_obj);
	if (var_put(&om.raw, ov.n)) goto out;

	for (size_t k = 0; k < ov.n; k++) {
		const obj* o = &ov.v[k];
		uint8_t c = o->cls;
		R->nobj[c]++;
		R->cls_raw[c] += o->span;
		uint32_t st = CLS_STRIDE[c];
		uint64_t ne = st ? o->span / st : 1;
		for (int f = 0; f < NFD; f++) {
			if (FD[f].cls != c) continue;
			for (uint64_t en = 0; en < ne; en++) {
				uint64_t a = o->addr + en * st + FD[f].off;
				uint64_t w = FD[f].w ? FD[f].w : o->span - FD[f].off;
				if (app(&fs[f].raw, view + a, w)) goto out;
			}
		}
		if (app(&cao[c].raw, view + o->addr, o->span)) goto out;
		uint64_t prev_end = k ? ov.v[k - 1].addr + ov.v[k - 1].span : 0;
		uint64_t gap = o->addr - prev_end;
		uint8_t cb = c | (o->mixed << 4);
		if (app(&om.raw, &cb, 1) || var_put(&om.raw, gap) || var_put(&om.raw, o->span)) goto out;
		// the same metadata split into its descriptor column, its address columns and a fixed
		// record
		if (app(&omd.raw, &cb, 1) || var_put(&oma.raw, gap) || var_put(&oma.raw, o->span) ||
			app(&omf.raw, &cb, 1) || le_put(&omf.raw, gap, 4) || le_put(&omf.raw, o->span, 4))
			goto out;
	}
	{
		uint64_t prev = 0;
		if (var_put(&bm.raw, L->n)) goto out;
		for (size_t i = 0; i < L->n; i++) {
			if (var_put(&bm.raw, L->b[i][0] - prev) || var_put(&bm.raw, L->b[i][1] - L->b[i][0]) ||
				le_put(&bmf.raw, L->b[i][0] - prev, 4) ||
				le_put(&bmf.raw, L->b[i][1] - L->b[i][0], 4))
				goto out;
			prev = L->b[i][1];
		}
	}
	for (size_t i = 0; i < L->n; i++)
		for (uint64_t a = L->b[i][0]; a < L->b[i][1]; a++) {
			if (app(&ao.raw, view + a, 1)) goto out;
			if (!I->cls[a] && app(&res.raw, view + a, 1)) goto out;
		}
	R->om_raw = om.raw.n;
	R->bm_raw = bm.raw.n;
	R->desc_raw = omd.raw.n;
	R->omf_raw = omf.raw.n;
	R->bmf_raw = bmf.raw.n;
	R->cls_raw[F_RES] = res.raw.n;
	uint64_t cls_sum = 0;
	for (int c = 0; c < F_NC; c++) cls_sum += R->cls_raw[c];
	R->accounting = cls_sum == R->live && ao.raw.n == R->live;

	if (X && X->train) {
		for (int f = 0; f < NFD; f++)
			if (take(&X->samp[f], &X->ns[f], fs[f].raw.p, fs[f].raw.n, DZ_CHUNK, DZ_PER_IMAGE))
				goto out;
		if (take_pages(&X->bsamp, &X->nbs, view, pl, npg, DZ_PAGES)) goto out;
		rc = 0;
		goto out;
	}

	derive_fields(I, view, &ov, &dfl, &dbh, &dhx, &dused, R);

	// every stream compressed, then checked by a real decode
	strm* all[] = {&om, &bm, &res, &ao};
	for (size_t i = 0; i < sizeof all / sizeof all[0]; i++)
		if (zpack(cc, all[i]) || zcheck(all[i])) goto out;
	for (int f = 0; f < NFD; f++) {
		if (X) {
			fs[f].dict = X->dict[f];
			fs[f].dn = X->dn[f];
		}
		if (zpack(cc, &fs[f]) || zcheck(&fs[f])) goto out;
		R->fld_raw[f] = fs[f].raw.n;
		R->fld_z[f] = fs[f].zn;
	}
	for (int c = 0; c < F_NC; c++)
		if (c != F_RES && zpack(cc, &cao[c])) goto out;
	strm* dd[] = {&dfl, &dbh, &dhx, &dused, &omd, &oma, &omf, &bmf};
	for (size_t i = 0; i < sizeof dd / sizeof dd[0]; i++)
		if (zpack(cc, dd[i])) goto out;
	R->desc_z = omd.zn;
	R->addr_z = oma.zn;
	R->omf_z = omf.zn;
	R->bmf_z = bmf.zn;

	R->om_z = om.zn;
	R->bm_z = bm.zn;
	R->res_z = res.zn;
	R->ao_z = ao.zn;
	R->ao_global = ao.zn + bm.zn;
	R->d_flags_z = dfl.zn;
	R->d_bkt_z = dbh.zn;
	R->d_hash_z = dhx.zn;
	R->d_used_z = dused.zn;
	for (int c = 0; c < F_NC; c++) R->cls_ao_z[c] = c == F_RES ? res.zn : cao[c].zn;
	uint64_t fr[F_NC] = {0};
	for (int f = 0; f < NFD; f++) {
		R->cls_tr_z[FD[f].cls] += fs[f].zn;
		fr[FD[f].cls] += fs[f].raw.n;
	}
	for (int c = 0; c < F_RES; c++) R->accounting &= fr[c] == R->cls_raw[c];
	R->cls_tr_z[F_RES] = res.zn;
	uint64_t fz = 0;
	for (int f = 0; f < NFD; f++) fz += fs[f].zn;
	R->transposed = fz + res.zn + om.zn + bm.zn;
	R->payload_z = fz;
	R->a4_total = fz + res.zn + omf.zn + bmf.zn;
	for (int c = 0; c < F_NC; c++) R->ao_class += R->cls_ao_z[c];
	R->ao_class += om.zn + bm.zn;
	R->roundtrip = rebuild_live(&bm, &om, fs, &res, &ao) == 0;

	// the derived row drops the stored string hashes, the bucket hashes of keyed entries and the
	// hash slots that rebuild; it adds the flags, the kept bucket hashes, the slot residue and the
	// table sizes
	uint64_t drop = fs[FD_STR_H].zn + fs[FD_BKT_H].zn + fs[FD_HASH].zn;
	uint64_t add = dfl.zn + dbh.zn + dhx.zn + dused.zn;
	R->derived = R->transposed - drop + add;

	// baselines on the same live bytes: zstd-1 per page, and whole-image zstd-19 with long matching
	size_t bound1 = ZSTD_compressBound(DM_PAGE);
	uint8_t* dst1 = malloc(bound1);
	int bdict = X && X->bdn;
	for (uint64_t pg = 0; pg < npg && dst1; pg++) {
		R->b1 += 4;
		if (!pl[pg]) continue;
		size_t z = bdict ? ZSTD_compress_usingDict(
							   cc, dst1, bound1, view + pg * DM_PAGE, DM_PAGE, X->bdict, X->bdn, 1
						   )
						 : ZSTD_compressCCtx(cc, dst1, bound1, view + pg * DM_PAGE, DM_PAGE, 1);
		if (!ZSTD_isError(z)) R->b1 += z;
	}
	free(dst1);
	ZSTD_CCtx* c2 = ZSTD_createCCtx();
	if (!c2) goto out;
	ZSTD_CCtx_setParameter(c2, ZSTD_c_compressionLevel, ZLVL);
	ZSTD_CCtx_setParameter(c2, ZSTD_c_enableLongDistanceMatching, 1);
	ZSTD_CCtx_setParameter(c2, ZSTD_c_windowLog, LDM_WINDOW_LOG);
	if (bdict) ZSTD_CCtx_loadDictionary(c2, X->bdict, X->bdn);
	size_t bound2 = ZSTD_compressBound(I->size);
	uint8_t* dst2 = malloc(bound2 ? bound2 : 1);
	if (dst2) {
		size_t z = ZSTD_compress2(c2, dst2, bound2, view, I->size);
		if (!ZSTD_isError(z)) R->b2 = z;
		free(dst2);
	}
	ZSTD_freeCCtx(c2);
	// A5: the residue alone under the baseline's coder; the dictionary variant uses the byte
	// dictionary
	R->res_ldm_ok = ldm_code(
						res.raw.n ? res.raw.p : EMPTY, res.raw.n, bdict ? X->bdict : NULL,
						bdict ? X->bdn : 0, &R->res_ldm_z
					) == 0;
	R->a5_total = fz + R->res_ldm_z + om.zn + bm.zn;
	rc = 0;
out:
	for (int f = 0; f < NFD; f++) strm_free(&fs[f]);
	strm* rest[] = {&res,    &om,  &bm,  &ao,  &cao[0], &cao[1], &cao[2], &cao[3], &cao[4],
					&cao[5], &dfl, &dbh, &dhx, &dused,  &omd,    &oma,    &omf,    &bmf};
	for (size_t i = 0; i < sizeof rest / sizeof rest[0]; i++) strm_free(rest[i]);
	free(ov.v);
	free(view);
	free(pl);
	ZSTD_freeCCtx(cc);
	return rc;
}

// #endregion

// #region output

static cJSON* row_json(
	const char* chain, const char* file, const char* family, uint64_t size, uint64_t base,
	const fres* R
) {
	cJSON *o = cJSON_CreateObject(), *fl = cJSON_CreateArray();
	cJSON_AddStringToObject(o, "chain", chain);
	cJSON_AddStringToObject(o, "image", file);
	cJSON_AddStringToObject(o, "family", family);
	cJSON_AddNumberToObject(o, "bytes", (double) size);
	cJSON_AddNumberToObject(o, "heap_base", (double) base);
	cJSON_AddNumberToObject(o, "live_bytes", (double) R->live);
	cJSON_AddNumberToObject(o, "blocks", (double) R->nblk);
	cJSON_AddBoolToObject(o, "roundtrip", R->roundtrip);
	cJSON_AddBoolToObject(o, "accounting", R->accounting);
	cJSON* cls = cJSON_CreateObject();
	for (int c = 0; c < F_NC; c++) {
		cJSON* e = cJSON_CreateObject();
		cJSON_AddNumberToObject(e, "objects", (double) R->nobj[c]);
		cJSON_AddNumberToObject(e, "bytes", (double) R->cls_raw[c]);
		cJSON_AddNumberToObject(e, "transposed_zstd19", (double) R->cls_tr_z[c]);
		cJSON_AddNumberToObject(e, "address_order_zstd19", (double) R->cls_ao_z[c]);
		cJSON_AddItemToObject(cls, CLS_NAME[c], e);
	}
	cJSON_AddItemToObject(o, "classes", cls);
	for (int f = 0; f < NFD; f++) {
		cJSON* e = cJSON_CreateObject();
		cJSON_AddStringToObject(e, "class", CLS_NAME[FD[f].cls]);
		cJSON_AddStringToObject(e, "field", FD[f].name);
		cJSON_AddNumberToObject(e, "bytes", (double) R->fld_raw[f]);
		cJSON_AddNumberToObject(e, "zstd19", (double) R->fld_z[f]);
		cJSON_AddItemToArray(fl, e);
	}
	cJSON_AddItemToObject(o, "fields", fl);
	cJSON* m = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "objects_bytes", (double) R->om_raw);
	cJSON_AddNumberToObject(m, "objects_zstd19", (double) R->om_z);
	cJSON_AddNumberToObject(m, "blocks_bytes", (double) R->bm_raw);
	cJSON_AddNumberToObject(m, "blocks_zstd19", (double) R->bm_z);
	cJSON_AddItemToObject(o, "metadata", m);
	cJSON* t = cJSON_CreateObject();
	cJSON_AddNumberToObject(t, "transposed_total", (double) R->transposed);
	cJSON_AddNumberToObject(t, "address_order_class_total", (double) R->ao_class);
	cJSON_AddNumberToObject(t, "address_order_global_total", (double) R->ao_global);
	cJSON_AddNumberToObject(t, "b1_zstd1_pages", (double) R->b1);
	cJSON_AddNumberToObject(t, "b2_zstd19_long", (double) R->b2);
	cJSON_AddItemToObject(o, "totals", t);
	cJSON* dv = cJSON_CreateObject();
	cJSON_AddNumberToObject(dv, "string_hashed", (double) R->str_hashed);
	cJSON_AddNumberToObject(dv, "string_hash_match", (double) R->str_match);
	cJSON_AddNumberToObject(dv, "bucket_keyed", (double) R->bkt_keyed);
	cJSON_AddNumberToObject(dv, "bucket_key_match", (double) R->bkt_match);
	cJSON_AddNumberToObject(dv, "hash_slots", (double) R->slots);
	cJSON_AddNumberToObject(dv, "hash_slots_exact", (double) R->slots_exact);
	cJSON_AddNumberToObject(dv, "flags_zstd19", (double) R->d_flags_z);
	cJSON_AddNumberToObject(dv, "bucket_h_kept_zstd19", (double) R->d_bkt_z);
	cJSON_AddNumberToObject(dv, "slot_residue_zstd19", (double) R->d_hash_z);
	cJSON_AddNumberToObject(dv, "table_sizes_zstd19", (double) R->d_used_z);
	cJSON_AddNumberToObject(dv, "derived_total", (double) R->derived);
	cJSON_AddItemToObject(o, "derived", dv);
	cJSON* cp = cJSON_CreateObject();
	cJSON_AddNumberToObject(cp, "payload_zstd19", (double) R->payload_z);
	cJSON_AddNumberToObject(cp, "residue_zstd19", (double) R->res_z);
	cJSON_AddNumberToObject(cp, "objects_joint_zstd19", (double) R->om_z);
	cJSON_AddNumberToObject(cp, "blocks_joint_zstd19", (double) R->bm_z);
	cJSON_AddNumberToObject(cp, "descriptor_column_zstd19", (double) R->desc_z);
	cJSON_AddNumberToObject(cp, "address_columns_zstd19", (double) R->addr_z);
	cJSON_AddNumberToObject(cp, "residue_ldm_zstd19_long", (double) R->res_ldm_z);
	cJSON_AddBoolToObject(cp, "residue_ldm_roundtrip", R->res_ldm_ok);
	cJSON_AddItemToObject(o, "components", cp);
	cJSON* abl = cJSON_CreateObject();
	cJSON_AddNumberToObject(abl, "A0_transposed_total", (double) R->transposed);
	cJSON_AddNumberToObject(abl, "A1_metadata_free_total", (double) (R->payload_z + R->res_z));
	cJSON_AddNumberToObject(abl, "A4_fixed_width_total", (double) R->a4_total);
	cJSON_AddNumberToObject(abl, "A4_fixed_objects_zstd19", (double) R->omf_z);
	cJSON_AddNumberToObject(abl, "A4_fixed_blocks_zstd19", (double) R->bmf_z);
	cJSON_AddNumberToObject(abl, "A5_transposed_ldm_total", (double) R->a5_total);
	cJSON_AddNumberToObject(abl, "A5_metadata_free_total", (double) (R->payload_z + R->res_ldm_z));
	cJSON_AddItemToObject(o, "ablations", abl);
	return o;
}

// #endregion

// #region entry

static int p4f_list(const char* dir, char*** names, int* n) {
	DIR* d = opendir(dir);
	if (!d) return -1;
	int cap = 0;
	*names = NULL;
	*n = 0;
	struct dirent* de;
	while ((de = readdir(d))) {
		size_t l = strlen(de->d_name);
		if (l < 5 || strcmp(de->d_name + l - 4, ".mem") != 0) continue;
		if (*n == cap) {
			cap = cap ? cap * 2 : 16;
			char** q = realloc(*names, cap * sizeof **names);
			if (!q) {
				closedir(d);
				return -1;
			}
			*names = q;
		}
		(*names)[(*n)++] = strdup(de->d_name);
	}
	closedir(d);
	return 0;
}

static int cmp_name(const void* a, const void* b) {
	return strcmp(*(char* const*) a, *(char* const*) b);
}

// appends an owned string to the path list
static int push_path(char*** v, int* n, int* cap, char* owned) {
	if (*n == *cap) {
		int c = *cap ? *cap * 2 : 64;
		char** q = realloc(*v, c * sizeof **v);
		if (!q) return 1;
		*v = q;
		*cap = c;
	}
	(*v)[(*n)++] = owned;
	return 0;
}

// dir arguments list their .mem images, peak copies included; a .mem argument is one image
static int collect_paths(int nd, char** args, char*** paths, int* np) {
	int cap = 0;
	*paths = NULL;
	*np = 0;
	for (int i = 0; i < nd; i++) {
		size_t l = strlen(args[i]);
		if (l > 4 && !strcmp(args[i] + l - 4, ".mem")) {
			if (push_path(paths, np, &cap, strdup(args[i]))) return 1;
			continue;
		}
		char** names;
		int n;
		if (p4f_list(args[i], &names, &n)) return 1;
		qsort(names, n, sizeof *names, cmp_name);
		for (int k = 0; k < n; k++) {
			char path[4096];
			snprintf(path, sizeof path, "%s/%s", args[i], names[k]);
			if (push_path(paths, np, &cap, strdup(path))) return 1;
			free(names[k]);
		}
		free(names);
	}
	return 0;
}

// one path per line; blank lines are skipped
static int read_list(const char* file, char*** paths, int* np) {
	dm_buf b = {0};
	dm_error err;
	int cap = 0;
	*paths = NULL;
	*np = 0;
	if (dm_read_file(file, &b, 1u << 26, &err)) {
		fprintf(stderr, "p4 fields: %s: %s\n", file, err.msg);
		return 1;
	}
	const char *p = (const char*) b.p, *e = p + b.n;
	while (p < e) {
		const char* nl = memchr(p, '\n', (size_t) (e - p));
		const char* end = nl ? nl : e;
		if (end > p && push_path(paths, np, &cap, strndup(p, (size_t) (end - p)))) {
			dm_buf_free(&b);
			return 1;
		}
		p = end + 1;
	}
	dm_buf_free(&b);
	return 0;
}

// the chain is the directory above the image
static const char* chain_of(const char* path, char* buf, size_t n) {
	snprintf(buf, n, "%s", path);
	char* s = strrchr(buf, '/');
	if (!s) return ".";
	*s = 0;
	s = strrchr(buf, '/');
	return s ? s + 1 : buf;
}

typedef struct {
	fres R;
	char family[64];
	uint64_t size, base;
} img_row;

// loads one image and analyzes it; *skip is set when the image has no live map
static int run_image(
	const char* path, const dm_static* st, uint64_t base, dctx* X, img_row* O, int* skip
) {
	dm_error err;
	dm_mem m;
	dm_alloc_map map;
	*skip = 0;
	memset(&map, 0, sizeof map);
	if (dm_raw_image_load(path, &m, &err)) {
		fprintf(stderr, "p4 fields: %s\n", err.msg);
		return 1;
	}
	if (dm_alloc_recognize_snapshot(path, &m, st, &map, &err) || map.nblocks == 0) {
		fprintf(stderr, "p4 fields: %s: no live map\n", path);
		*skip = 1;
		dm_alloc_map_free(&map);
		dm_mem_free(&m);
		return 0;
	}
	p4_img I = {.m = &m, .size = m.size, .base = base < m.size ? base : m.size, .signed_char = 1};
	I.cls = calloc(m.size ? m.size : 1, 1);
	live_t L = {map.blocks, map.nblocks};
	memset(&O->R, 0, sizeof O->R);
	int rc = !I.cls || analyze(&I, &L, &O->R, X);
	if (rc)
		fprintf(stderr, "p4 fields: %s: analysis failed\n", path);
	else {
		snprintf(O->family, sizeof O->family, "%s", map.family);
		O->size = m.size;
		O->base = I.base;
	}
	free(I.cls);
	dm_alloc_map_free(&map);
	dm_mem_free(&m);
	return rc;
}

static cJSON* dict_json(const dctx* X, int ntrain, int tskip, const char* train) {
	cJSON *o = cJSON_CreateObject(), *fl = cJSON_CreateArray();
	cJSON_AddStringToObject(o, "train_list", train);
	cJSON_AddNumberToObject(o, "train_images", ntrain);
	cJSON_AddNumberToObject(o, "train_skipped_no_live_map", tskip);
	cJSON_AddNumberToObject(o, "capacity_per_stream", DZ_CAP);
	for (int f = 0; f < NFD; f++) {
		cJSON* e = cJSON_CreateObject();
		cJSON_AddStringToObject(e, "class", CLS_NAME[FD[f].cls]);
		cJSON_AddStringToObject(e, "field", FD[f].name);
		cJSON_AddNumberToObject(e, "samples", (double) X->ns[f]);
		cJSON_AddNumberToObject(e, "dict_bytes", (double) X->dn[f]);
		cJSON_AddItemToArray(fl, e);
	}
	cJSON_AddItemToObject(o, "field_dicts", fl);
	cJSON* bd = cJSON_CreateObject();
	cJSON_AddNumberToObject(bd, "samples", (double) X->nbs);
	cJSON_AddNumberToObject(bd, "dict_bytes", (double) X->bdn);
	cJSON_AddItemToObject(o, "byte_dict", bd);
	return o;
}

static int fields_run(int nd, char** args, const char* module, const char* out, const char* train) {
	dm_buf mod = {0};
	dm_error err;
	dm_static* st = NULL;
	if (dm_read_file(module, &mod, 64u << 20, &err) || dm_static_analyze(mod.p, mod.n, &st, &err)) {
		fprintf(stderr, "p4 fields: module %s: %s\n", module, err.msg);
		dm_buf_free(&mod);
		return 1;
	}
	uint64_t base = (uint64_t) dm_init_extent(st) * DM_PAGE;
	char **paths = NULL, **tpaths = NULL;
	int np = 0, nt = 0, rc = 0, skipped = 0, tskip = 0;
	dctx X;
	memset(&X, 0, sizeof X);
	dctx* XP = NULL;
	if (collect_paths(nd, args, &paths, &np)) {
		fprintf(stderr, "p4 fields: cannot list the arguments\n");
		rc = 1;
	}
	if (!rc && train) {
		XP = &X;
		X.train = 1;
		if (read_list(train, &tpaths, &nt)) rc = 1;
		for (int i = 0; i < nt && !rc; i++) {
			img_row O;
			int skip = 0;
			if (run_image(tpaths[i], st, base, XP, &O, &skip))
				rc = 1;
			else
				tskip += skip;
		}
		X.train = 0;
		if (!rc && dict_train_all(&X)) rc = 1;
	}
	cJSON *root = cJSON_CreateObject(), *images = cJSON_CreateArray();
	cJSON* mj = cJSON_CreateObject();
	cJSON_AddStringToObject(mj, "path", module);
	cJSON_AddNumberToObject(mj, "bytes", (double) mod.n);
	cJSON_AddNumberToObject(mj, "data_extent", (double) base);
	cJSON_AddItemToObject(root, "module", mj);
	cJSON_AddStringToObject(root, "hash_mode", "signed");
	cJSON_AddStringToObject(
		root, "regime",
		"live-byte-exact: live dlmalloc payloads from the allocator map; freed and data bytes are "
		"outside the "
		"denominator; zend structures validated by p4zend.c"
	);
	cJSON_AddStringToObject(
		root, "dictionary_variant",
		XP ? "zstd dictionaries trained on the train list: one per field stream and one for the "
			 "byte "
			 "baseline (per-page zstd-1 and whole-image zstd-19 long); the dictionaries are "
			 "shipped once "
			 "and are not in the per-image totals"
		   : "none"
	);
	if (XP) cJSON_AddItemToObject(root, "dictionaries", dict_json(&X, nt, tskip, train));
	for (int i = 0; i < np && rc == 0; i++) {
		img_row O;
		int skip = 0;
		if (run_image(paths[i], st, base, XP, &O, &skip)) {
			rc = 1;
			break;
		}
		if (skip) {
			skipped++;
			continue;
		}
		char cb[4096];
		const char* chain = chain_of(paths[i], cb, sizeof cb);
		const char* file = strrchr(paths[i], '/') ? strrchr(paths[i], '/') + 1 : paths[i];
		cJSON_AddItemToArray(images, row_json(chain, file, O.family, O.size, O.base, &O.R));
		printf(
			"%s/%s: live %llu, transposed %llu, address order %llu, b2 %llu, "
			"derived %llu, roundtrip %s\n",
			chain, file, (unsigned long long) O.R.live, (unsigned long long) O.R.transposed,
			(unsigned long long) O.R.ao_class, (unsigned long long) O.R.b2,
			(unsigned long long) O.R.derived, O.R.roundtrip ? "ok" : "FAIL"
		);
	}
	if (rc == 0) {
		cJSON_AddNumberToObject(root, "skipped_no_live_map", skipped);
		cJSON_AddItemToObject(root, "images", images);
		char* txt = cJSON_Print(root);
		FILE* f = txt ? fopen(out, "w") : NULL;
		if (!f)
			rc = 1;
		else {
			fputs(txt, f);
			fputc('\n', f);
			fclose(f);
		}
		free(txt);
	}
	cJSON_Delete(root);
	for (int i = 0; i < np; i++) free(paths[i]);
	for (int i = 0; i < nt; i++) free(tpaths[i]);
	free(paths);
	free(tpaths);
	dctx_free(&X);
	dm_static_free(st);
	dm_buf_free(&mod);
	return rc;
}

int dm_p4_fields_main(int argc, char** argv) {
	const char *module = NULL, *out = NULL, *train = NULL;
	char** args = calloc(argc + 1, sizeof *args);
	int nd = 0;
	for (int i = 2; args && i < argc; i++) {
		if (!strcmp(argv[i], "--module") && i + 1 < argc)
			module = argv[++i];
		else if (!strcmp(argv[i], "--out") && i + 1 < argc)
			out = argv[++i];
		else if (!strcmp(argv[i], "--dict-from") && i + 1 < argc)
			train = argv[++i];
		else if (argv[i][0] != '-')
			args[nd++] = argv[i];
		else
			nd = -1;
		if (nd < 0) break;
	}
	int ok = argc >= 2 && !strcmp(argv[1], "fields") && args && nd > 0 && module && out;
	if (!ok) {
		fprintf(
			stderr,
			"usage: derived p4 fields <chain-dir|image.mem>... --module <wasm> --out <json> "
			"[--dict-from <train-list>]\n"
		);
		free(args);
		return 1;
	}
	int rc = fields_run(nd, args, module, out, train);
	free(args);
	return rc;
}

// #endregion
