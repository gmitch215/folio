#include "p4prov.h"

#include "engine.h"
#include "p4pack.h"
#include "p4zend.h"
#include "stage.h"
#include "util.h"
#include "zstd.h"

#include "../../vendor/cjson/cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PV_MIN 16  // shortest span worth a reference, as in p4pack.c
#define PV_GAP 16  // largest metadata gap a constant-delta run may cross
#define PV_WLOG 27 // the baseline window (p4fields.c LDM_WINDOW_LOG)
#define PV_ZLVL 19
#define PV_NARM 5
#define PV_REGIME                                                                                  \
	"byte-exact totals (every span verified byte for byte, G4 rebased words "                      \
	"included); coverage over the manifest's live payload bytes; references are the pack, "        \
	"the module and the same-site train images"

// reference filter: every same-site train image, or only those outside the held image's capture
// directory (other-class also drops the same leading route word, drupal-warm-admin is warm)
enum
{
	PV_KEEP_ALL,
	PV_KEEP_OTHER_CHAIN,
	PV_KEEP_OTHER_CLASS
};
static const char* const pv_keep_names[3] = {"none", "other-chain", "other-class"};

// #region types

// a live payload [a, b) and its typed class (K_CLASS, K_FUNC or K_TEXT), or K_NONE
typedef struct {
	uint64_t a, b;
	uint8_t cls;
} pv_blk;

typedef struct {
	uint8_t hit; // 1 when one artifact holds the whole payload
	uint32_t art;
	uint64_t off;
} pv_hit;

// image [pos, pos + len) is rebuilt from artifact art at off; with rebase, heap words move by delta
typedef struct {
	uint64_t pos, len, off;
	uint32_t art;
	uint8_t rebase;
	int64_t delta;
} pv_span;

typedef struct {
	pv_span* s;
	size_t n, cap;
} pv_spans;

// a typed object of a train image (art is the train index), keyed for the G4 join
typedef struct {
	uint64_t key, a, n, lo, hi;
	uint32_t art;
	uint8_t cls;
} pv_obj;

typedef struct {
	uint64_t nspan, dropped, covered, covered_live, refs_raw, refs_z, resid, resid_z, total, mism,
		cap_hits;
} pv_arm;

typedef struct {
	uint8_t* p;
	size_t n, cap;
} pv_buf;

// #endregion

// #region buffers and codecs

static int pv_push(pv_spans* o, pv_span s) {
	if (o->n == o->cap) {
		size_t cap = o->cap ? o->cap * 2 : 1024;
		pv_span* p = realloc(o->s, cap * sizeof *p);
		if (!p) return -1;
		o->s = p;
		o->cap = cap;
	}
	o->s[o->n++] = s;
	return 0;
}

static int pv_bput(pv_buf* b, const void* p, size_t n) {
	if (b->n + n > b->cap) {
		size_t cap = b->cap ? b->cap : 4096;
		while (cap < b->n + n) cap *= 2;
		uint8_t* q = realloc(b->p, cap);
		if (!q) return -1;
		b->p = q;
		b->cap = cap;
	}
	memcpy(b->p + b->n, p, n);
	b->n += n;
	return 0;
}

static int pv_bvar(pv_buf* b, uint64_t v) {
	uint8_t t[10];
	size_t k = 0;
	while (v >= 0x80) {
		t[k++] = (uint8_t) (v | 0x80);
		v >>= 7;
	}
	t[k++] = (uint8_t) v;
	return pv_bput(b, t, k);
}

static uint64_t pv_zig(int64_t d) {
	return ((uint64_t) d << 1) ^ (uint64_t) (d >> 63);
}

// compressed size at level 19; ldm adds long-distance matching over the baseline window
static int pv_zstd(const uint8_t* src, size_t n, int ldm, size_t* out) {
	size_t cap = ZSTD_compressBound(n);
	uint8_t* dst = malloc(cap);
	ZSTD_CCtx* cc = ZSTD_createCCtx();
	size_t r = 0;
	int ok = dst && cc;
	if (ok) {
		r = ZSTD_CCtx_setParameter(cc, ZSTD_c_compressionLevel, PV_ZLVL);
		if (!ZSTD_isError(r) && ldm)
			r = ZSTD_CCtx_setParameter(cc, ZSTD_c_enableLongDistanceMatching, 1);
		if (!ZSTD_isError(r) && ldm) r = ZSTD_CCtx_setParameter(cc, ZSTD_c_windowLog, PV_WLOG);
		if (!ZSTD_isError(r)) r = ZSTD_compress2(cc, dst, cap, src, n);
		ok = !ZSTD_isError(r);
	}
	ZSTD_freeCCtx(cc);
	free(dst);
	if (!ok) return -1;
	*out = r;
	return 0;
}

// #endregion

// #region block classes and keys

static uint32_t pv_le32(const uint8_t* p) {
	return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

// the class that covers at least 90% of the payload, or K_NONE
static uint8_t pv_block_cls(const uint8_t* cls, uint64_t a, uint64_t b) {
	static const uint8_t kinds[3] = {K_CLASS, K_FUNC, K_TEXT};
	uint64_t cnt[3] = {0, 0, 0};
	for (uint64_t i = a; i < b; i++)
		for (int k = 0; k < 3; k++)
			if (cls[i] == kinds[k]) {
				cnt[k]++;
				break;
			}
	int best = 0;
	for (int k = 1; k < 3; k++)
		if (cnt[k] > cnt[best]) best = k;
	return cnt[best] * 10 >= (b - a) * 9 ? kinds[best] : K_NONE;
}

// the payloads of one image in address order, with their classes; cls may be NULL (all K_NONE)
static pv_blk* pv_blocks(
	const dm_alloc_map* M, uint64_t base, uint64_t n, const uint8_t* cls, size_t* nb
) {
	pv_blk* b = calloc(M->nblocks ? M->nblocks : 1, sizeof *b);
	*nb = 0;
	if (!b) return NULL;
	for (size_t i = 0; i < M->nblocks; i++) {
		uint64_t a = M->blocks[i][0], e = M->blocks[i][1];
		if (a < base || e <= a || e > n) continue;
		b[*nb].a = a;
		b[*nb].b = e;
		b[*nb].cls = cls ? pv_block_cls(cls, a, e) : K_NONE;
		(*nb)++;
	}
	return b;
}

// the words of a payload, with the heap words in [lo, hi) zeroed so that a rebase can differ
static uint64_t pv_key(const uint8_t* p, uint64_t n, uint8_t cls, uint64_t lo, uint64_t hi) {
	uint64_t h = 1469598103934665603ULL ^ cls ^ n;
	for (uint64_t i = 0; i + 4 <= n; i += 4) {
		uint32_t w = pv_le32(p + i);
		if (w >= lo && w < hi) w = 0;
		h = (h ^ w) * 1099511628211ULL;
	}
	return h;
}

// y rebased by delta equals x: a heap word of y must be a heap word of x at the same delta
static int pv_rebase_ok(
	const uint8_t* x, uint64_t xlo, uint64_t xhi, const uint8_t* y, uint64_t ylo, uint64_t yhi,
	uint64_t n, int64_t delta
) {
	uint64_t i = 0;
	for (; i + 4 <= n; i += 4) {
		uint32_t wx = pv_le32(x + i), wy = pv_le32(y + i);
		if (wy >= ylo && wy < yhi) {
			if (wx < xlo || wx >= xhi || (int64_t) wx - (int64_t) wy != delta) return 0;
		}
		else if (wx != wy) {
			return 0;
		}
	}
	for (; i < n; i++)
		if (x[i] != y[i]) return 0;
	return 1;
}

static int pv_objs(
	uint32_t art, const uint8_t* buf, uint64_t n, const pv_blk* b, size_t nb, uint64_t lo,
	uint64_t hi, pv_obj** out, size_t* nout, size_t* capout
) {
	for (size_t i = 0; i < nb; i++) {
		uint64_t len = b[i].b - b[i].a;
		if (b[i].cls == K_NONE || len < PV_MIN || b[i].b > n) continue;
		if (*nout == *capout) {
			size_t cap = *capout ? *capout * 2 : 1024;
			pv_obj* p = realloc(*out, cap * sizeof *p);
			if (!p) return -1;
			*out = p;
			*capout = cap;
		}
		(*out)[(*nout)++] = (pv_obj){
			.key = pv_key(buf + b[i].a, len, b[i].cls, lo, hi),
			.a = b[i].a,
			.n = len,
			.lo = lo,
			.hi = hi,
			.art = art,
			.cls = b[i].cls
		};
	}
	return 0;
}

static int pv_cmp_obj(const void* x, const void* y) {
	const pv_obj *a = x, *b = y;
	return (a->key > b->key) - (a->key < b->key);
}

static void pv_sort_objs(pv_obj* o, size_t n) {
	qsort(o, n, sizeof *o, pv_cmp_obj);
}

// #endregion

// #region spans

// G0: every greedy match of the corpus scan, as P3 counts them
static int pv_g0(const dm_p4_corpus* c, const uint8_t* img, size_t n, pv_spans* o, uint64_t* cap) {
	dm_p4_matches ms = {0};
	int rc = dm_p4_scan(c, img, n, &ms);
	for (size_t i = 0; !rc && i < ms.n; i++) {
		const dm_p4_match* m = &ms.m[i];
		pv_span s = {.pos = m->pos, .len = m->len, .off = m->off, .art = m->art};
		if (pv_push(o, s)) rc = -1;
	}
	*cap += ms.cap_hits;
	dm_p4_matches_free(&ms);
	return rc;
}

// G1: a payload whose whole bytes are one copy in an artifact; scanning the payload alone finds it
static int pv_g1(
	const dm_p4_corpus* c, const uint8_t* img, const pv_blk* b, size_t nb, pv_hit* h, uint64_t* cap
) {
	for (size_t i = 0; i < nb; i++) {
		uint64_t len = b[i].b - b[i].a;
		h[i] = (pv_hit){0};
		if (len < PV_MIN) continue;
		dm_p4_matches ms = {0};
		int rc = dm_p4_scan(c, img + b[i].a, len, &ms);
		if (!rc && ms.n == 1 && ms.m[0].pos == 0 && ms.m[0].len == len)
			h[i] = (pv_hit){.hit = 1, .art = ms.m[0].art, .off = ms.m[0].off};
		*cap += ms.cap_hits;
		dm_p4_matches_free(&ms);
		if (rc) return -1;
	}
	return 0;
}

// G2: address-adjacent full payloads whose gaps and payloads are one copy at a constant delta
static void pv_g2(
	const dm_p4_corpus* c, const uint8_t* img, const pv_blk* b, const pv_hit* h, size_t nb,
	pv_spans* o
) {
	int open = 0;
	pv_span r = {0};
	for (size_t i = 0; i < nb; i++) {
		if (!h[i].hit) {
			if (open) (void) pv_push(o, r);
			open = 0;
			continue;
		}
		uint64_t re = r.pos + r.len;
		int extend = open && r.art == h[i].art && b[i].a >= re && b[i].a - re <= PV_GAP &&
					 h[i].off == r.off + (b[i].a - r.pos) &&
					 h[i].off + (b[i].b - b[i].a) <= c->art[r.art].len &&
					 !memcmp(img + re, c->buf + c->art[r.art].base + r.off + r.len, b[i].b - re);
		if (extend) {
			r.len = b[i].b - r.pos;
			continue;
		}
		if (open) (void) pv_push(o, r);
		r = (pv_span){.pos = b[i].a, .len = b[i].b - b[i].a, .off = h[i].off, .art = h[i].art};
		open = 1;
	}
	if (open) (void) pv_push(o, r);
}

// G3: artifacts [lo, hi) that are present whole in the image; the image is indexed as a corpus
static int pv_g3(
	const dm_p4_corpus* c, uint32_t lo, uint32_t hi, const uint8_t* img, size_t n, pv_spans* o
) {
	dm_p4_corpus ci = {0};
	int rc = dm_p4_corpus_add(&ci, "image", img, n) || dm_p4_corpus_index(&ci);
	for (uint32_t a = lo; !rc && a < hi; a++) {
		uint64_t len = c->art[a].len;
		dm_p4_matches ms = {0};
		rc = dm_p4_scan(&ci, c->buf + c->art[a].base, len, &ms);
		for (size_t i = 0; !rc && i < ms.n; i++)
			if (ms.m[i].pos == 0 && ms.m[i].len == len &&
				pv_push(o, (pv_span){.pos = ms.m[i].off, .len = len, .art = a}))
				rc = -1;
		dm_p4_matches_free(&ms);
	}
	dm_p4_corpus_free(&ci);
	return rc;
}

// G4: typed payloads whose same-class train twin matches after the heap words move by one delta;
// gart maps a train index to its artifact in c, or UINT32_MAX when the filter dropped it
static int pv_g4(
	const dm_p4_corpus* c, const uint8_t* img, size_t n, uint64_t lo, uint64_t hi, const pv_blk* b,
	size_t nb, const pv_obj* tr, size_t ntr, const uint32_t* gart, pv_spans* o, size_t* mism
) {
	for (size_t i = 0; i < nb; i++) {
		uint64_t len = b[i].b - b[i].a;
		if (b[i].cls == K_NONE || len < PV_MIN || b[i].b > n) continue;
		const uint8_t* x = img + b[i].a;
		uint64_t key = pv_key(x, len, b[i].cls, lo, hi);
		size_t l = 0, r = ntr;
		while (l < r) {
			size_t m = l + (r - l) / 2;
			if (tr[m].key < key)
				l = m + 1;
			else
				r = m;
		}
		int tried = 0, done = 0;
		for (size_t j = l; !done && j < ntr && tr[j].key == key; j++) {
			uint32_t ga = gart[tr[j].art];
			if (ga == UINT32_MAX || tr[j].n != len || tr[j].cls != b[i].cls) continue;
			tried++;
			const uint8_t* y = c->buf + c->art[ga].base + tr[j].a;
			int64_t delta = (int64_t) b[i].a - (int64_t) tr[j].a;
			if (!pv_rebase_ok(x, lo, hi, y, tr[j].lo, tr[j].hi, len, delta)) continue;
			if (pv_push(
					o, (pv_span){
						   .pos = b[i].a,
						   .len = len,
						   .off = tr[j].a,
						   .art = ga,
						   .rebase = 1,
						   .delta = delta
					   }
				))
				return -1;
			done = 1;
		}
		if (!done && tried) (*mism)++;
	}
	return 0;
}

// #endregion

// #region cost

static int pv_cmp_span(const void* x, const void* y) {
	const pv_span *a = x, *b = y;
	return (a->pos > b->pos) - (a->pos < b->pos);
}

// the reference stream (identities, then one record per span) and the residual, both measured
static int pv_cost(
	const dm_p4_corpus* c, const uint8_t* img, size_t n, pv_spans* s, const pv_blk* b, size_t nb,
	pv_arm* r
) {
	memset(r, 0, sizeof *r);
	qsort(s->s, s->n, sizeof *s->s, pv_cmp_span);
	uint32_t* ids = malloc(c->nart ? c->nart * sizeof *ids : 1);
	pv_buf names = {0}, recs = {0}, resid = {0}, refs = {0};
	if (!ids) return -1;
	memset(ids, 0xff, c->nart * sizeof *ids);
	uint32_t nid = 0;
	uint64_t prev = 0;
	size_t j = 0;
	int rc = 0;
	for (size_t i = 0; !rc && i < s->n; i++) {
		const pv_span* p = &s->s[i];
		if (p->pos < prev) {
			r->dropped++;
			continue;
		}
		if (p->art >= c->nart || p->off + p->len > c->art[p->art].len) {
			rc = -1;
			break;
		}
		if (!p->rebase && memcmp(img + p->pos, c->buf + c->art[p->art].base + p->off, p->len)) {
			rc = -1;
			break;
		}
		if (ids[p->art] == UINT32_MAX) {
			const char* nm = c->art[p->art].name;
			ids[p->art] = nid++;
			if (pv_bvar(&names, strlen(nm)) || pv_bput(&names, nm, strlen(nm))) rc = -1;
		}
		uint8_t tf = p->rebase;
		if (pv_bvar(&recs, p->pos - prev) || pv_bvar(&recs, ids[p->art]) ||
			pv_bvar(&recs, p->off) || pv_bvar(&recs, p->len) || pv_bput(&recs, &tf, 1) ||
			(p->rebase && pv_bvar(&recs, pv_zig(p->delta))) ||
			pv_bput(&resid, img + prev, p->pos - prev))
			rc = -1;
		uint64_t end = p->pos + p->len;
		while (j < nb && b[j].b <= p->pos) j++;
		for (size_t k = j; k < nb && b[k].a < end; k++) {
			uint64_t lo = p->pos > b[k].a ? p->pos : b[k].a, hi = end < b[k].b ? end : b[k].b;
			if (hi > lo) r->covered_live += hi - lo;
		}
		prev = end;
		r->nspan++;
		r->covered += p->len;
	}
	if (!rc && pv_bput(&resid, img + prev, n - prev)) rc = -1;
	if (!rc && (pv_bvar(&refs, nid) || pv_bput(&refs, names.p, names.n) ||
				pv_bvar(&refs, r->nspan) || pv_bput(&refs, recs.p, recs.n)))
		rc = -1;
	size_t z = 0;
	if (!rc && pv_zstd(refs.p, refs.n, 0, &z)) rc = -1;
	r->refs_raw = refs.n;
	r->refs_z = z;
	r->resid = resid.n;
	if (!rc && pv_zstd(resid.p, resid.n, 1, &z)) rc = -1;
	r->resid_z = z;
	r->total = r->refs_z + r->resid_z;
	free(ids);
	free(names.p);
	free(recs.p);
	free(resid.p);
	free(refs.p);
	return rc;
}

// #endregion

// #region command

static void label_of(const char* p, char* chain, size_t nc, char* file, size_t nf) {
	const char *s1 = NULL, *s2 = NULL;
	for (const char* q = p; *q; q++)
		if (*q == '/') {
			s2 = s1;
			s1 = q;
		}
	const char* f = s1 ? s1 + 1 : p;
	const char* d = s2 ? s2 + 1 : p;
	snprintf(file, nf, "%s", f);
	snprintf(chain, nc, "%.*s", s1 ? (int) (s1 - d) : 0, d);
}

// the leading route word after the site: drupal-warm-admin and drupal-warm-bust are both warm
static int pv_same_class(const char* a, const char* b) {
	const char *x = strchr(a, '-'), *y = strchr(b, '-');
	if (!x || !y) return 0;
	size_t n = strcspn(x + 1, "-");
	return n == strcspn(y + 1, "-") && !strncmp(x + 1, y + 1, n);
}

// whether train image path may be a reference of held image path under mode
static int pv_keep(int mode, const char* held, const char* train) {
	if (mode == PV_KEEP_ALL) return 1;
	char hc[256], hf[256], tc[256], tf[256];
	label_of(held, hc, sizeof hc, hf, sizeof hf);
	label_of(train, tc, sizeof tc, tf, sizeof tf);
	if (!strcmp(hc, tc)) return 0;
	return mode != PV_KEEP_OTHER_CLASS || !pv_same_class(hc, tc);
}

// the corpus a held image is matched against: the pack, the module, then the kept train images
static int pv_refs(
	dm_p4_corpus* c, uint32_t* npack, uint32_t* gart, const char* pack, const dm_buf* mod,
	const dm_buf* tb, char** train, const uint8_t* keep, int ntrain
) {
	dm_p4_corpus_free(c);
	*c = (dm_p4_corpus){0};
	if (dm_p4_load_pack(c, pack)) return -1;
	*npack = c->nart;
	if (dm_p4_corpus_add(c, "module", mod->p, mod->n)) return -1;
	for (int t = 0; t < ntrain; t++) {
		gart[t] = UINT32_MAX;
		if (!keep[t]) continue;
		char chain[256], file[256], lab[512];
		label_of(train[t], chain, sizeof chain, file, sizeof file);
		snprintf(lab, sizeof lab, "train:%s/%s", chain, file);
		if (dm_p4_corpus_add(c, lab, tb[t].p, tb[t].n)) return -1;
		gart[t] = c->nart - 1;
	}
	return dm_p4_corpus_index(c);
}

static cJSON* arm_json(const pv_arm* a, uint64_t live) {
	cJSON* o = cJSON_CreateObject();
	cJSON_AddNumberToObject(o, "nspan", (double) a->nspan);
	cJSON_AddNumberToObject(o, "dropped", (double) a->dropped);
	cJSON_AddNumberToObject(o, "covered", (double) a->covered);
	cJSON_AddNumberToObject(o, "covered_live", (double) a->covered_live);
	cJSON_AddNumberToObject(o, "coverage", live ? (double) a->covered_live / (double) live : 0.0);
	cJSON_AddNumberToObject(o, "refs_raw", (double) a->refs_raw);
	cJSON_AddNumberToObject(o, "refs_z", (double) a->refs_z);
	cJSON_AddNumberToObject(o, "resid", (double) a->resid);
	cJSON_AddNumberToObject(o, "resid_z", (double) a->resid_z);
	cJSON_AddNumberToObject(o, "total", (double) a->total);
	cJSON_AddNumberToObject(o, "mism", (double) a->mism);
	cJSON_AddNumberToObject(o, "cap_hits", (double) a->cap_hits);
	return o;
}

static const char* opt_next(int argc, char** argv, int* i) {
	if (*i + 1 >= argc) return NULL;
	return argv[++*i];
}

static int write_json(const char* out, cJSON* root) {
	char* txt = cJSON_Print(root);
	dm_error err = {0};
	int rc = txt && dm_write_file(out, txt, strlen(txt), &err) == DM_OK ? 0 : -1;
	free(txt);
	return rc;
}

// one held image through the five arms; returns a row, with "skipped" set when it is not dlmalloc
static cJSON* held_row(
	const char* path, const dm_p4_corpus* c, uint32_t npack, uint32_t modart, const dm_static* st,
	uint64_t dbase, const pv_obj* to, size_t nto, const uint32_t* gart, size_t nref, int want_base,
	int* rc
) {
	char chain[256], file[256], lab[512];
	label_of(path, chain, sizeof chain, file, sizeof file);
	snprintf(lab, sizeof lab, "%s/%s", chain, file);
	cJSON* row = cJSON_CreateObject();
	cJSON_AddStringToObject(row, "chain", chain);
	cJSON_AddStringToObject(row, "image", file);
	dm_error err = {0};
	dm_buf hb = {0};
	dm_mem m;
	dm_alloc_map M;
	memset(&M, 0, sizeof M);
	uint8_t* cls = NULL;
	pv_blk* bl = NULL;
	pv_hit* hits = NULL;
	pv_spans S[PV_NARM] = {0};
	pv_arm A[PV_NARM] = {0};
	int have_m = 0;
	if (dm_read_file(path, &hb, 0, &err) || dm_raw_image_load(path, &m, &err)) {
		cJSON_AddStringToObject(row, "skipped", err.msg[0] ? err.msg : "unreadable image");
		goto out;
	}
	have_m = 1;
	if (dm_alloc_recognize_snapshot(path, &m, st, &M, &err) || strcmp(M.family, "dlmalloc") != 0) {
		cJSON_AddStringToObject(row, "skipped", "no dlmalloc map");
		cJSON_AddStringToObject(row, "family", M.family);
		goto out;
	}
	if (dm_p4_live_classes(&m, st, &M, &cls)) {
		cJSON_AddStringToObject(row, "skipped", "class arrays out of memory");
		goto out;
	}
	size_t nb = 0;
	bl = pv_blocks(&M, dbase, hb.n, cls, &nb);
	hits = calloc(nb ? nb : 1, sizeof *hits);
	if (!bl || !hits) goto oom;
	// the coded image is the live view (freed bytes zero), the same view P9's base is taken on
	uint8_t* view = calloc(hb.n ? hb.n : 1, 1);
	if (!view) goto oom;
	for (size_t i = 0; i < nb; i++) memcpy(view + bl[i].a, hb.p + bl[i].a, bl[i].b - bl[i].a);
	free(hb.p);
	hb.p = view;
	uint64_t live = 0;
	for (size_t i = 0; i < nb; i++) live += bl[i].b - bl[i].a;
	uint64_t lo = M.heap_base_used, hi = (M.a_max ? M.a_max : lo) + M.trailing_free;
	uint64_t cap0 = 0, cap1 = 0, mism = 0;
	double t0 = dm_mono();
	if (pv_g0(c, hb.p, hb.n, &S[0], &cap0)) goto oom;
	if (pv_g1(c, hb.p, bl, nb, hits, &cap1)) goto oom;
	for (size_t i = 0; i < nb; i++)
		if (hits[i].hit &&
			pv_push(
				&S[1],
				(pv_span){
					.pos = bl[i].a, .len = bl[i].b - bl[i].a, .off = hits[i].off, .art = hits[i].art
				}
			))
			goto oom;
	pv_g2(c, hb.p, bl, hits, nb, &S[2]);
	if (pv_g3(c, 0, npack, hb.p, hb.n, &S[3])) goto oom;
	for (size_t i = 0; i < S[0].n; i++) {
		pv_span* s = &S[0].s[i];
		if (s->art == modart && s->pos == 0 && s->len >= dbase &&
			pv_push(&S[3], (pv_span){.pos = 0, .len = dbase, .off = s->off, .art = modart}))
			goto oom;
	}
	if (pv_g4(c, hb.p, hb.n, lo, hi, bl, nb, to, nto, gart, &S[4], &mism)) goto oom;
	double t1 = dm_mono();
	for (int g = 0; g < PV_NARM; g++) {
		if (pv_cost(c, hb.p, hb.n, &S[g], bl, nb, &A[g])) goto oom;
	}
	A[0].cap_hits = cap0;
	A[1].cap_hits = cap1;
	A[4].mism = mism;
	cJSON* arms = cJSON_CreateObject();
	static const char* const gname[PV_NARM] = {"G0", "G1", "G2", "G3", "G4"};
	for (int g = 0; g < PV_NARM; g++) cJSON_AddItemToObject(arms, gname[g], arm_json(&A[g], live));
	cJSON_AddItemToObject(row, "arms", arms);
	cJSON_AddNumberToObject(row, "bytes", (double) hb.n);
	cJSON_AddNumberToObject(row, "blocks", (double) nb);
	cJSON_AddNumberToObject(row, "live_bytes", (double) live);
	cJSON_AddNumberToObject(row, "heap_lo", (double) lo);
	cJSON_AddNumberToObject(row, "heap_hi", (double) hi);
	cJSON_AddStringToObject(row, "family", M.family);
	cJSON_AddNumberToObject(row, "refs", (double) nref);
	cJSON_AddNumberToObject(row, "secs_scan", t1 - t0);
	if (want_base) {
		size_t bz = 0;
		if (pv_zstd(hb.p, hb.n, 1, &bz)) goto oom;
		cJSON_AddNumberToObject(row, "base_recomputed", (double) bz);
	}
	printf(
		"%s: live %llu, coverage G0 %.4f G1 %.4f G2 %.4f G3 %.4f G4 %.4f\n", lab,
		(unsigned long long) live, (double) A[0].covered_live / (double) live,
		(double) A[1].covered_live / (double) live, (double) A[2].covered_live / (double) live,
		(double) A[3].covered_live / (double) live, (double) A[4].covered_live / (double) live
	);
	fflush(stdout);
	goto out;
oom:
	cJSON_AddStringToObject(row, "skipped", "out of memory, a failed scan or a failed span check");
	*rc = 1;
out:
	for (int g = 0; g < PV_NARM; g++) free(S[g].s);
	free(bl);
	free(hits);
	free(cls);
	dm_buf_free(&hb);
	if (have_m) dm_mem_free(&m);
	dm_alloc_map_free(&M);
	return row;
}

int dm_p4_prov_main(int argc, char** argv) {
	const char *module = NULL, *pack = NULL, *out = NULL;
	int want_base = 0, keep_mode = PV_KEEP_ALL;
	char **train = calloc((size_t) argc, sizeof *train),
		 **held = calloc((size_t) argc, sizeof *held);
	int ntrain = 0, nheld = 0, rc = 0;
	if (!train || !held) return 1;
	for (int i = 2; i < argc; i++) {
		const char* a = argv[i];
		if (!strcmp(a, "--base"))
			want_base = 1;
		else if (!strcmp(a, "--other-chain")) {
			if (keep_mode == PV_KEEP_ALL) keep_mode = PV_KEEP_OTHER_CHAIN;
		}
		else if (!strcmp(a, "--other-class"))
			keep_mode = PV_KEEP_OTHER_CLASS;
		else if (!strcmp(a, "--module"))
			module = opt_next(argc, argv, &i);
		else if (!strcmp(a, "--pack"))
			pack = opt_next(argc, argv, &i);
		else if (!strcmp(a, "--out"))
			out = opt_next(argc, argv, &i);
		else if (!strcmp(a, "--train")) {
			const char* v = opt_next(argc, argv, &i);
			if (v) train[ntrain++] = (char*) v;
		}
		else if (!strncmp(a, "--", 2)) {
			fprintf(stderr, "p4 provenance: unknown option %s\n", a);
			rc = 1;
		}
		else {
			held[nheld++] = (char*) a;
		}
	}
	if (rc || !module || !pack || !out || !nheld || !ntrain) {
		fprintf(
			stderr, "usage: p4 provenance <image.mem>... --module <wasm> --pack <dir> "
					"--train <image.mem>... --out <json> [--base] [--other-chain] [--other-class]\n"
		);
		free(train);
		free(held);
		return 1;
	}
	dm_buf mod = {0};
	dm_error err = {0};
	dm_static* st = NULL;
	dm_p4_corpus c = {0};
	pv_obj* to = NULL;
	size_t nto = 0, capto = 0;
	dm_buf* tb = calloc((size_t) ntrain, sizeof *tb);
	uint32_t* gart = calloc((size_t) ntrain, sizeof *gart);
	uint8_t *keep = calloc((size_t) ntrain, 1), *last = calloc((size_t) ntrain, 1);
	int have_refs = 0;
	uint32_t npack = 0;
	cJSON *root = cJSON_CreateObject(), *rows = cJSON_CreateArray();
	cJSON_AddStringToObject(root, "regime", PV_REGIME);
	cJSON_AddStringToObject(root, "module", module);
	cJSON_AddStringToObject(root, "pack", pack);
	cJSON_AddStringToObject(root, "exclude", pv_keep_names[keep_mode]);
	cJSON_AddItemToObject(root, "images", rows);
	if (!tb || !gart || !keep || !last) goto fail;
	if (dm_read_file(module, &mod, 64u << 20, &err) || dm_static_analyze(mod.p, mod.n, &st, &err)) {
		fprintf(stderr, "p4 provenance: module %s: %s\n", module, err.msg);
		goto fail;
	}
	uint64_t dbase = (uint64_t) dm_init_extent(st) * DM_PAGE;
	for (int t = 0; t < ntrain; t++) {
		if (dm_read_file(train[t], &tb[t], 0, &err)) {
			fprintf(stderr, "p4 provenance: train %s: %s\n", train[t], err.msg);
			goto fail;
		}
	}
	// the train side: its own payloads, classes and heap range, keyed once per process
	for (int t = 0; t < ntrain; t++) {
		dm_mem m;
		dm_alloc_map M;
		uint8_t* cls = NULL;
		memset(&M, 0, sizeof M);
		if (dm_raw_image_load(train[t], &m, &err)) {
			fprintf(stderr, "p4 provenance: train %s: %s\n", train[t], err.msg);
			goto fail;
		}
		int bad_map = dm_alloc_recognize_snapshot(train[t], &m, st, &M, &err) ||
					  strcmp(M.family, "dlmalloc") || dm_p4_live_classes(&m, st, &M, &cls);
		if (bad_map) {
			fprintf(stderr, "p4 provenance: train %s: no dlmalloc map (%s)\n", train[t], err.msg);
			dm_alloc_map_free(&M);
			dm_mem_free(&m);
			goto fail;
		}
		size_t nb = 0;
		pv_blk* bl = pv_blocks(&M, dbase, tb[t].n, cls, &nb);
		uint64_t lo = M.heap_base_used, hi = (M.a_max ? M.a_max : lo) + M.trailing_free;
		int bad = !bl || pv_objs((uint32_t) t, tb[t].p, tb[t].n, bl, nb, lo, hi, &to, &nto, &capto);
		free(bl);
		free(cls);
		dm_alloc_map_free(&M);
		dm_mem_free(&m);
		if (bad) goto fail;
	}
	pv_sort_objs(to, nto);
	cJSON_AddNumberToObject(root, "train_objects", (double) nto);
	for (int h = 0; h < nheld; h++) {
		size_t nref = 0;
		for (int t = 0; t < ntrain; t++) {
			keep[t] = (uint8_t) pv_keep(keep_mode, held[h], train[t]);
			nref += keep[t];
		}
		if (!have_refs || memcmp(keep, last, ntrain)) {
			if (pv_refs(&c, &npack, gart, pack, &mod, tb, train, keep, ntrain)) goto fail;
			memcpy(last, keep, ntrain);
			have_refs = 1;
		}
		int row_rc = 0;
		cJSON* row =
			held_row(held[h], &c, npack, npack, st, dbase, to, nto, gart, nref, want_base, &row_rc);
		cJSON_AddItemToArray(rows, row);
		if (row_rc) rc = 1;
		if (write_json(out, root)) rc = 1;
	}
	if (rc == 0) printf("provenance: %d images written to %s\n", nheld, out);
	goto done;
fail:
	rc = 1;
done:
	if (rc) fprintf(stderr, "p4 provenance: failed\n");
	free(to);
	dm_p4_corpus_free(&c);
	dm_static_free(st);
	dm_buf_free(&mod);
	if (tb)
		for (int t = 0; t < ntrain; t++) dm_buf_free(&tb[t]);
	free(tb);
	free(gart);
	free(keep);
	free(last);
	cJSON_Delete(root);
	free(train);
	free(held);
	return rc;
}

// #endregion
