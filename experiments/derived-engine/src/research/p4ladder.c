#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "engine.h"
#include "p4ladder.h"
#include "stage.h"
#include "util.h"
#include "zstd.h"

#include "../../vendor/cjson/cJSON.h"

// #region helpers

#define P4_PAGE DM_PAGE
#define P4_WL_MAX 31 // zstd's 64-bit window ceiling
#define P4_HDR 8u    // size header of a whole-image frame in the layout count
#define P4_CDC_MIN 2048u
#define P4_CDC_AVG 8192u
#define P4_CDC_MAX 16384u
#define P4_CDC_WIN 65536u
#define FNV_OFF 0xcbf29ce484222325ull
#define FNV_PRIME 0x100000001b3ull

typedef struct {
	ZSTD_CCtx* cc;
	ZSTD_DCtx* dc;
} zctx;

static int ceil_log2(uint64_t x) {
	int b = 10;
	while (b < P4_WL_MAX && (1ull << b) < x) b++;
	return b;
}

static uint64_t fnv(const uint8_t* p, size_t n) {
	uint64_t h = FNV_OFF;
	for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * FNV_PRIME;
	return h;
}

// size is mixed in first so a block and a prefix of it hash apart
static uint64_t fnv_block(const uint8_t* p, size_t n) {
	uint64_t h = FNV_OFF;
	for (int i = 0; i < 8; i++) h = (h ^ ((uint64_t) n >> (8 * i) & 0xff)) * FNV_PRIME;
	for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * FNV_PRIME;
	return h;
}

static size_t clamp_at(uint64_t v, size_t n) {
	return v < n ? (size_t) v : n;
}

// whole-buffer zstd with long-distance matching; ref (may be NULL) is a reference prefix
static size_t zs_whole(
	zctx* z, uint8_t* dst, size_t cap, const uint8_t* src, size_t n, int level, const uint8_t* ref,
	size_t nref, double* secs
) {
	double t0 = dm_mono();
	ZSTD_CCtx_reset(z->cc, ZSTD_reset_session_only);
	ZSTD_CCtx_setParameter(z->cc, ZSTD_c_compressionLevel, level);
	ZSTD_CCtx_setParameter(z->cc, ZSTD_c_enableLongDistanceMatching, 1);
	ZSTD_CCtx_setParameter(z->cc, ZSTD_c_windowLog, ceil_log2((uint64_t) n + nref));
	ZSTD_CCtx_setPledgedSrcSize(z->cc, n);
	ZSTD_CCtx_refPrefix(z->cc, ref, nref);
	ZSTD_outBuffer ob = {dst, cap, 0};
	ZSTD_inBuffer ib = {src, n, 0};
	size_t r = ZSTD_compressStream2(z->cc, &ob, &ib, ZSTD_e_end);
	if (secs) *secs = dm_mono() - t0;
	if (ZSTD_isError(r) || r != 0) return 0;
	return ob.pos;
}

static int zd_whole(
	zctx* z, uint8_t* dst, size_t n, const uint8_t* src, size_t ns, const uint8_t* ref, size_t nref,
	double* secs
) {
	double t0 = dm_mono();
	ZSTD_DCtx_reset(z->dc, ZSTD_reset_session_only);
	ZSTD_DCtx_setParameter(z->dc, ZSTD_d_windowLogMax, P4_WL_MAX);
	ZSTD_DCtx_refPrefix(z->dc, ref, nref);
	ZSTD_outBuffer ob = {dst, n, 0};
	ZSTD_inBuffer ib = {src, ns, 0};
	size_t r = ZSTD_decompressStream(z->dc, &ob, &ib);
	if (secs) *secs = dm_mono() - t0;
	return !ZSTD_isError(r) && r == 0 && ob.pos == n;
}

// copy of cur with every dead range zeroed; map may be NULL (nothing dead)
static uint8_t* live_copy(
	const uint8_t* cur, size_t n, const dm_alloc_map* map, uint64_t* dead, size_t* nranges
) {
	uint8_t* v = malloc(n ? n : 1);
	if (!v) return NULL;
	memcpy(v, cur, n);
	*dead = 0;
	*nranges = 0;
	if (!map) return v;
	for (size_t i = 0; i < map->nranges; i++) {
		size_t s = clamp_at(map->ranges[i][0], n), e = clamp_at(map->ranges[i][1], n);
		if (e <= s) continue;
		memset(v + s, 0, e - s);
		*dead += e - s;
		(*nranges)++;
	}
	return v;
}

static int is_zero(const uint8_t* p, size_t n) {
	for (size_t i = 0; i < n; i++)
		if (p[i]) return 0;
	return 1;
}

// zstd level 1 per 4 KiB page, the catalog's unit; the decode is checked page by page
static int zs_pages(zctx* z, const uint8_t* buf, size_t n, dm_p4_rung* r, uint64_t* zeros) {
	size_t np = (n + P4_PAGE - 1) / P4_PAGE, bound = ZSTD_compressBound(P4_PAGE);
	uint8_t* frames = malloc(np * bound + 1);
	uint32_t* lens = malloc(np * sizeof *lens + 1);
	if (!frames || !lens) {
		free(frames);
		free(lens);
		return DM_ENOMEM;
	}
	uint64_t total = 0;
	*zeros = 0;
	double t0 = dm_mono();
	int rc = DM_OK;
	for (size_t p = 0; p < np && rc == DM_OK; p++) {
		size_t off = p * P4_PAGE, len = n - off < P4_PAGE ? n - off : P4_PAGE;
		if (is_zero(buf + off, len)) (*zeros)++;
		size_t c = ZSTD_compressCCtx(z->cc, frames + p * bound, bound, buf + off, len, 1);
		if (ZSTD_isError(c))
			rc = DM_EIO;
		else {
			lens[p] = (uint32_t) c;
			total += c;
		}
	}
	r->enc_s = dm_mono() - t0;
	int ok = rc == DM_OK;
	uint8_t page[P4_PAGE];
	t0 = dm_mono();
	for (size_t p = 0; ok && p < np; p++) {
		size_t off = p * P4_PAGE, len = n - off < P4_PAGE ? n - off : P4_PAGE;
		size_t d = ZSTD_decompressDCtx(z->dc, page, P4_PAGE, frames + p * bound, lens[p]);
		ok = !ZSTD_isError(d) && d == len && !memcmp(page, buf + off, len);
	}
	r->dec_s = dm_mono() - t0;
	r->present = rc == DM_OK;
	r->coded = total;
	r->metadata = 4 * (uint64_t) np;
	r->verified = ok;
	free(frames);
	free(lens);
	return rc;
}

// one whole-image rung; the decode is compared with src, so verified means byte-exact
static int run_whole(
	zctx* z, const uint8_t* src, size_t n, int level, const uint8_t* ref, size_t nref, dm_p4_rung* r
) {
	size_t bound = ZSTD_compressBound(n);
	uint8_t *c = malloc(bound), *back = malloc(n ? n : 1);
	if (!c || !back) {
		free(c);
		free(back);
		return DM_ENOMEM;
	}
	size_t cn = zs_whole(z, c, bound, src, n, level, ref, nref, &r->enc_s);
	r->present = cn != 0;
	if (cn) {
		r->coded = cn;
		r->metadata = P4_HDR;
		r->verified = zd_whole(z, back, n, c, cn, ref, nref, &r->dec_s) && !memcmp(back, src, n);
	}
	free(c);
	free(back);
	return DM_OK;
}

// #endregion

// #region content-defined chunks

typedef struct {
	uint64_t h, off;
	uint32_t len;
} cchunk;

static int cmp_cchunk(const void* a, const void* b) {
	const cchunk *x = a, *y = b;
	if (x->h != y->h) return x->h < y->h ? -1 : 1;
	if (x->off != y->off) return x->off < y->off ? -1 : 1;
	return 0;
}

// first index whose (h, off) is at least (h, off)
static size_t lower(const cchunk* a, size_t n, uint64_t h, uint64_t off) {
	size_t lo = 0, hi = n;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (a[mid].h < h || (a[mid].h == h && a[mid].off < off))
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

// splitmix64 table; fixed seed so cut points are reproducible across runs
static void cdc_gear(uint64_t gear[256]) {
	uint64_t x = 0x9e3779b97f4a7c15ull;
	for (int i = 0; i < 256; i++) {
		uint64_t v = (x += 0x9e3779b97f4a7c15ull);
		v = (v ^ (v >> 30)) * 0xbf58476d1ce4e5b9ull;
		v = (v ^ (v >> 27)) * 0x94d049bb133111ebull;
		gear[i] = v ^ (v >> 31);
	}
}

// gear hash cut point (FastCDC shape: 2 KiB min, 8 KiB average, 16 KiB max)
static size_t cdc_cut(const uint64_t* gear, const uint8_t* p, size_t n) {
	if (n <= P4_CDC_MIN) return n;
	size_t lim = n < P4_CDC_MAX ? n : P4_CDC_MAX;
	const uint64_t ms = (1ull << 15) - 1, ml = (1ull << 11) - 1;
	uint64_t fp = 0;
	for (size_t i = 0; i < lim; i++) {
		fp = (fp << 1) + gear[p[i]];
		if (i < P4_CDC_MIN) continue;
		if (i < P4_CDC_AVG && !(fp & ms)) return i + 1;
		if (i >= P4_CDC_AVG && !(fp & ml)) return i + 1;
	}
	return lim;
}

static size_t cdc_chunks(const uint64_t* gear, const uint8_t* buf, size_t n, cchunk** out) {
	size_t cap = n / P4_CDC_MIN + 2, k = 0, pos = 0;
	cchunk* a = malloc(cap * sizeof *a);
	if (!a) return 0;
	while (pos < n) {
		size_t len = cdc_cut(gear, buf + pos, n - pos);
		a[k].off = pos;
		a[k].len = (uint32_t) len;
		a[k].h = fnv(buf + pos, len);
		k++;
		pos += len;
	}
	*out = a;
	return k;
}

// match shares of child chunks against parent chunks; window 0 means any offset
static double cdc_share(
	const uint64_t* gear, const uint8_t* cur, size_t n, const uint8_t* par, size_t np,
	uint64_t window, size_t* nchunks
) {
	cchunk *pc = NULL, *cc = NULL;
	size_t npc = cdc_chunks(gear, par, np, &pc), ncc = cdc_chunks(gear, cur, n, &cc);
	*nchunks = ncc;
	if (!pc || !cc || npc == 0) {
		free(pc);
		free(cc);
		return 0;
	}
	qsort(pc, npc, sizeof *pc, cmp_cchunk);
	uint64_t matched = 0;
	for (size_t i = 0; i < ncc; i++) {
		const cchunk* c = &cc[i];
		uint64_t lo = window && c->off > window ? c->off - window : 0;
		uint64_t hi = window ? c->off + window : UINT64_MAX;
		for (size_t k = lower(pc, npc, c->h, lo); k < npc && pc[k].h == c->h && pc[k].off <= hi;
			 k++) {
			if (pc[k].len == c->len && !memcmp(par + pc[k].off, cur + c->off, c->len)) {
				matched += c->len;
				break;
			}
		}
	}
	free(pc);
	free(cc);
	return n ? (double) matched / (double) n : 0;
}

// #endregion

// #region allocation matching

typedef struct {
	uint64_t h;
	size_t idx;
} hidx;

static int cmp_hidx(const void* a, const void* b) {
	const hidx *x = a, *y = b;
	if (x->h != y->h) return x->h < y->h ? -1 : 1;
	return x->idx < y->idx ? -1 : x->idx > y->idx;
}

// a live block with an identical parent block costs one 8-byte reference; the rest go to one
// reference-conditioned zstd-19 stream of the parent's live view
static int b5_measure(
	zctx* z, const uint8_t* cv, size_t n, const dm_alloc_map* cm, const uint8_t* pv, size_t np,
	const dm_alloc_map* pm, dm_p4_image* out
) {
	if (!cm || !pm || cm->nblocks == 0 || pm->nblocks == 0) return DM_OK;
	size_t nbp = pm->nblocks, nbc = cm->nblocks;
	hidx* ix = malloc(nbp * sizeof *ix);
	uint8_t* miss = malloc(n ? n : 1);
	if (!ix || !miss) {
		free(ix);
		free(miss);
		return DM_ENOMEM;
	}
	double t0 = dm_mono();
	for (size_t i = 0; i < nbp; i++) {
		size_t s = clamp_at(pm->blocks[i][0], np), e = clamp_at(pm->blocks[i][1], np);
		if (e < s) e = s;
		ix[i].h = fnv_block(pv + s, e - s);
		ix[i].idx = i;
	}
	qsort(ix, nbp, sizeof *ix, cmp_hidx);
	uint64_t hits = 0, misses = 0, hit_bytes = 0;
	size_t mlen = 0;
	for (size_t j = 0; j < nbc; j++) {
		size_t s = clamp_at(cm->blocks[j][0], n), e = clamp_at(cm->blocks[j][1], n);
		if (e < s) e = s;
		size_t len = e - s;
		uint64_t h = fnv_block(cv + s, len);
		int hit = 0;
		hidx key = {h, 0};
		size_t lo = 0, hi = nbp;
		while (lo < hi) {
			size_t mid = lo + (hi - lo) / 2;
			if (ix[mid].h < key.h)
				lo = mid + 1;
			else
				hi = mid;
		}
		for (size_t k = lo; !hit && k < nbp && ix[k].h == h; k++) {
			size_t pi = ix[k].idx;
			size_t ps = clamp_at(pm->blocks[pi][0], np), pe = clamp_at(pm->blocks[pi][1], np);
			if (pe >= ps && pe - ps == len && !memcmp(pv + ps, cv + s, len)) hit = 1;
		}
		if (hit) {
			hits++;
			hit_bytes += len;
		}
		else {
			misses++;
			memcpy(miss + mlen, cv + s, len);
			mlen += len;
		}
	}
	dm_p4_rung* r = &out->b5;
	r->present = 1;
	r->metadata = 8u * (uint64_t) nbc + P4_HDR;
	r->coded = 8u * hits;
	r->enc_s = dm_mono() - t0;
	r->verified = 1;
	if (mlen) {
		size_t bound = ZSTD_compressBound(mlen);
		uint8_t *c = malloc(bound), *back = malloc(mlen);
		if (!c || !back) {
			free(c);
			free(back);
			free(ix);
			free(miss);
			return DM_ENOMEM;
		}
		double zsecs = 0;
		size_t cn = zs_whole(z, c, bound, miss, mlen, 19, pv, np, &zsecs);
		r->enc_s += zsecs;
		if (!cn)
			r->present = 0;
		else {
			r->coded += cn;
			r->verified =
				zd_whole(z, back, mlen, c, cn, pv, np, &r->dec_s) && !memcmp(back, miss, mlen);
		}
		free(c);
		free(back);
	}
	out->b5_hits = hits;
	out->b5_misses = misses;
	out->b5_hit_bytes = hit_bytes;
	free(ix);
	free(miss);
	return DM_OK;
}

// #endregion

// #region measure

int dm_p4_measure(
	const uint8_t* cur, size_t n, const dm_alloc_map* cur_map, const uint8_t* par, size_t np,
	const dm_alloc_map* par_map, dm_p4_image* out, dm_error* err
) {
	memset(out, 0, sizeof *out);
	out->raw = n;
	out->b0 = (dm_p4_rung){.present = 1, .coded = n, .verified = 1};
	zctx z = {ZSTD_createCCtx(), ZSTD_createDCtx()};
	uint8_t *view = NULL, *pview = NULL;
	int rc = DM_OK;
	if (!z.cc || !z.dc) {
		rc = dm_err_set(err, DM_ENOMEM, "p4 ladder: zstd contexts");
		goto done;
	}
	rc = zs_pages(&z, cur, n, &out->b1, &out->zero_pages);
	if (rc) {
		rc = dm_err_set(err, rc, "p4 ladder: page zstd");
		goto done;
	}
	if ((rc = run_whole(&z, cur, n, 3, NULL, 0, &out->b2_l3)) ||
		(rc = run_whole(&z, cur, n, 19, NULL, 0, &out->b2_l19))) {
		rc = dm_err_set(err, rc, "p4 ladder: whole-image zstd");
		goto done;
	}
	if (cur_map) {
		view = live_copy(cur, n, cur_map, &out->dead_bytes, &out->dead_ranges);
		if (!view) {
			rc = dm_err_set(err, DM_ENOMEM, "p4 ladder: live view");
			goto done;
		}
		out->live_blocks = cur_map->nblocks;
		uint64_t zeros;
		rc = zs_pages(&z, view, n, &out->b3_page, &zeros);
		if (!rc) rc = run_whole(&z, view, n, 3, NULL, 0, &out->b3_l3);
		if (!rc) rc = run_whole(&z, view, n, 19, NULL, 0, &out->b3_l19);
		if (rc) {
			rc = dm_err_set(err, rc, "p4 ladder: live view zstd");
			goto done;
		}
		out->b3_page.metadata += 8u * out->dead_ranges;
		out->b3_l3.metadata += 8u * out->dead_ranges;
		out->b3_l19.metadata += 8u * out->dead_ranges;
	}
	if (par) {
		rc = run_whole(&z, cur, n, 19, par, np, &out->b4_l19);
		if (rc) {
			rc = dm_err_set(err, rc, "p4 ladder: parent-prefix zstd");
			goto done;
		}
		uint64_t gear[256];
		cdc_gear(gear);
		out->cdc_present = 1;
		out->cdc_share_w64k = cdc_share(gear, cur, n, par, np, P4_CDC_WIN, &out->cdc_chunks);
		out->cdc_share_any = cdc_share(gear, cur, n, par, np, 0, &out->cdc_chunks);
		if (par_map && cur_map) {
			uint64_t pdead;
			size_t pranges;
			pview = live_copy(par, np, par_map, &pdead, &pranges);
			if (!pview) {
				rc = dm_err_set(err, DM_ENOMEM, "p4 ladder: parent live view");
				goto done;
			}
			rc = b5_measure(&z, view, n, cur_map, pview, np, par_map, out);
			if (rc) {
				rc = dm_err_set(err, rc, "p4 ladder: allocation matching");
				goto done;
			}
		}
	}
done:
	ZSTD_freeCCtx(z.cc);
	ZSTD_freeDCtx(z.dc);
	free(view);
	free(pview);
	return rc;
}

// #endregion

// #region cli

static int cmp_name(const void* a, const void* b) {
	return strcmp(*(char* const*) a, *(char* const*) b);
}

static const char* chain_class(const char* base) {
	if (!strncmp(base, "drupal-peaks-", 13)) return "drupal-peaks";
	if (!strncmp(base, "thunder-peaks-", 14)) return "thunder-peaks";
	if (!strcmp(base, "thunder-warm")) return "thunder-warm";
	return "other";
}

// loads a .mem image into a flat buffer of its file size and recognizes its dead and live blocks
static int load_image(
	const char* path, const dm_static* st, uint8_t** buf, size_t* n, dm_alloc_map* map, dm_error* e
) {
	struct stat sb;
	if (stat(path, &sb) != 0) return dm_err_set(e, DM_EIO, "stat %s", path);
	dm_mem m;
	if (dm_snapshot_load(path, &m, e) != DM_OK) return e->code;
	size_t len = (size_t) sb.st_size;
	uint8_t* b = malloc(len ? len : 1);
	if (!b) {
		dm_mem_free(&m);
		return dm_err_set(e, DM_ENOMEM, "image buffer");
	}
	for (size_t off = 0; off < len; off += P4_PAGE) {
		const uint8_t* src = dm_mem_page(&m, (uint32_t) (off / P4_PAGE));
		size_t k = len - off < P4_PAGE ? len - off : P4_PAGE;
		if (src)
			memcpy(b + off, src, k);
		else
			memset(b + off, 0, k);
	}
	int rc = dm_alloc_recognize(&m, st, map, e);
	dm_mem_free(&m);
	if (rc != DM_OK) {
		free(b);
		return rc;
	}
	*buf = b;
	*n = len;
	return DM_OK;
}

static cJSON* rung_json(const dm_p4_rung* r, const char* regime) {
	cJSON* o = cJSON_CreateObject();
	cJSON_AddBoolToObject(o, "present", r->present);
	if (!r->present) return o;
	cJSON_AddStringToObject(o, "regime", regime);
	cJSON_AddNumberToObject(o, "coded", (double) r->coded);
	cJSON_AddNumberToObject(o, "metadata", (double) r->metadata);
	cJSON_AddNumberToObject(o, "enc_s", r->enc_s);
	cJSON_AddNumberToObject(o, "dec_s", r->dec_s);
	cJSON_AddBoolToObject(o, "verified", r->verified);
	return o;
}

static cJSON* image_json(
	const char* name, size_t index, const char* parent, const dm_p4_image* m,
	const dm_alloc_map* map
) {
	cJSON* o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "image", name);
	cJSON_AddNumberToObject(o, "index", (double) index);
	if (parent)
		cJSON_AddStringToObject(o, "parent", parent);
	else
		cJSON_AddNullToObject(o, "parent");
	cJSON_AddNumberToObject(o, "raw", (double) m->raw);
	cJSON_AddNumberToObject(o, "zero_pages", (double) m->zero_pages);
	cJSON* rec = cJSON_AddObjectToObject(o, "recognized");
	cJSON_AddStringToObject(rec, "family", map->family);
	cJSON_AddNumberToObject(rec, "confidence", map->confidence);
	cJSON_AddNumberToObject(rec, "dead_bytes", (double) m->dead_bytes);
	cJSON_AddNumberToObject(rec, "dead_ranges", (double) m->dead_ranges);
	cJSON_AddNumberToObject(rec, "blocks", (double) m->live_blocks);
	cJSON* rungs = cJSON_AddObjectToObject(o, "rungs");
	const char *exact = "byte-exact", *live = "live-byte-exact";
	cJSON_AddItemToObject(rungs, "B0", rung_json(&m->b0, exact));
	cJSON_AddItemToObject(rungs, "B1", rung_json(&m->b1, exact));
	cJSON_AddItemToObject(rungs, "B2_l3", rung_json(&m->b2_l3, exact));
	cJSON_AddItemToObject(rungs, "B2_l19", rung_json(&m->b2_l19, exact));
	cJSON_AddItemToObject(rungs, "B3_page", rung_json(&m->b3_page, live));
	cJSON_AddItemToObject(rungs, "B3_l3", rung_json(&m->b3_l3, live));
	cJSON_AddItemToObject(rungs, "B3_l19", rung_json(&m->b3_l19, live));
	cJSON_AddItemToObject(rungs, "B4_l19", rung_json(&m->b4_l19, "reference-conditioned"));
	cJSON_AddItemToObject(rungs, "B5", rung_json(&m->b5, "live-byte-exact, reference-conditioned"));
	if (m->cdc_present) {
		cJSON* c = cJSON_AddObjectToObject(o, "cdc");
		cJSON_AddNumberToObject(c, "chunks", (double) m->cdc_chunks);
		cJSON_AddNumberToObject(c, "share_w64k", m->cdc_share_w64k);
		cJSON_AddNumberToObject(c, "share_any", m->cdc_share_any);
	}
	if (m->b5.present) {
		cJSON* b = cJSON_AddObjectToObject(o, "b5");
		cJSON_AddNumberToObject(b, "hits", (double) m->b5_hits);
		cJSON_AddNumberToObject(b, "misses", (double) m->b5_misses);
		cJSON_AddNumberToObject(b, "hit_bytes", (double) m->b5_hit_bytes);
	}
	return o;
}

static int run_chain(const char* dir, const dm_static* st, cJSON* chains) {
	char clean[PATH_MAX];
	snprintf(clean, sizeof clean, "%s", dir);
	size_t cl = strlen(clean);
	while (cl > 1 && clean[cl - 1] == '/') clean[--cl] = '\0';
	const char* base = strrchr(clean, '/');
	base = base ? base + 1 : clean;
	DIR* d = opendir(clean);
	if (!d) {
		fprintf(stderr, "p4 ladder: cannot open %s\n", clean);
		return 1;
	}
	char** names = NULL;
	size_t nn = 0, cap = 0;
	struct dirent* de;
	while ((de = readdir(d)) != NULL) {
		size_t l = strlen(de->d_name);
		if (l < 5 || strcmp(de->d_name + l - 4, ".mem") != 0) continue;
		if (nn == cap) {
			cap = cap ? cap * 2 : 64;
			char** grown = realloc(names, cap * sizeof *names);
			if (!grown) {
				fprintf(stderr, "p4 ladder: out of memory\n");
				closedir(d);
				return 1;
			}
			names = grown;
		}
		names[nn++] = strdup(de->d_name);
	}
	closedir(d);
	qsort(names, nn, sizeof *names, cmp_name);

	cJSON* ch = cJSON_CreateObject();
	cJSON_AddStringToObject(ch, "chain", base);
	cJSON_AddStringToObject(ch, "class", chain_class(base));
	cJSON* images = cJSON_AddArrayToObject(ch, "images");
	cJSON_AddItemToArray(chains, ch);

	uint8_t* prev = NULL;
	size_t prev_n = 0;
	const char* prev_name = NULL;
	dm_alloc_map prev_map;
	memset(&prev_map, 0, sizeof prev_map);
	int rc = 0;
	for (size_t i = 0; i < nn; i++) {
		char path[PATH_MAX];
		snprintf(path, sizeof path, "%s/%s", clean, names[i]);
		uint8_t* buf = NULL;
		size_t n = 0;
		dm_alloc_map map;
		memset(&map, 0, sizeof map);
		dm_error e = {0};
		if (load_image(path, st, &buf, &n, &map, &e) != DM_OK) {
			fprintf(stderr, "p4 ladder: %s: %s\n", path, e.msg);
			cJSON* bad = cJSON_CreateObject();
			cJSON_AddStringToObject(bad, "image", names[i]);
			cJSON_AddStringToObject(bad, "error", e.msg);
			cJSON_AddItemToArray(images, bad);
			rc = 1;
			dm_alloc_map_free(&prev_map);
			free(prev);
			prev = NULL;
			prev_name = NULL;
			memset(&prev_map, 0, sizeof prev_map);
			continue;
		}
		dm_p4_image m;
		double t0 = dm_mono();
		int mrc = dm_p4_measure(buf, n, &map, prev, prev_n, prev ? &prev_map : NULL, &m, &e);
		fprintf(stderr, "p4 ladder: %s %s %.1fs\n", base, names[i], dm_mono() - t0);
		if (mrc != DM_OK) {
			fprintf(stderr, "p4 ladder: %s: %s\n", path, e.msg);
			rc = 1;
			cJSON* bad = cJSON_CreateObject();
			cJSON_AddStringToObject(bad, "image", names[i]);
			cJSON_AddStringToObject(bad, "error", e.msg);
			cJSON_AddItemToArray(images, bad);
		}
		else {
			cJSON_AddItemToArray(images, image_json(names[i], i, prev_name, &m, &map));
		}
		dm_alloc_map_free(&prev_map);
		free(prev);
		prev = buf;
		prev_n = n;
		prev_name = names[i];
		prev_map = map;
	}
	dm_alloc_map_free(&prev_map);
	free(prev);
	for (size_t i = 0; i < nn; i++) free(names[i]);
	free(names);
	return rc;
}

int dm_p4_main(int argc, char** argv) {
	const char *module = NULL, *out = NULL;
	const char* dirs[256];
	int nd = 0;
	if (argc < 2 || strcmp(argv[1], "ladder") != 0) {
		fprintf(stderr, "usage: derived p4 ladder <chain-dir>... --module <wasm> --out <json>\n");
		return 1;
	}
	for (int i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--module") && i + 1 < argc)
			module = argv[++i];
		else if (!strcmp(argv[i], "--out") && i + 1 < argc)
			out = argv[++i];
		else if (nd < 256)
			dirs[nd++] = argv[i];
		else {
			fprintf(stderr, "p4 ladder: more than 256 chain dirs\n");
			return 1;
		}
	}
	if (!module || !out || nd == 0) {
		fprintf(stderr, "usage: derived p4 ladder <chain-dir>... --module <wasm> --out <json>\n");
		return 1;
	}
	dm_error e = {0};
	dm_buf mb = {0};
	if (dm_read_file(module, &mb, 1u << 28, &e) != DM_OK) {
		fprintf(stderr, "p4 ladder: %s\n", e.msg);
		return 1;
	}
	dm_static* st = NULL;
	if (dm_static_analyze(mb.p, mb.n, &st, &e) != DM_OK) {
		fprintf(stderr, "p4 ladder: module: %s\n", e.msg);
		dm_buf_free(&mb);
		return 1;
	}
	cJSON* root = cJSON_CreateObject();
	cJSON* mod = cJSON_AddObjectToObject(root, "module");
	cJSON_AddStringToObject(mod, "path", module);
	cJSON_AddNumberToObject(mod, "bytes", (double) mb.n);
	cJSON* chains = cJSON_AddArrayToObject(root, "chains");
	int rc = 0;
	for (int i = 0; i < nd; i++) rc |= run_chain(dirs[i], st, chains);
	char* txt = cJSON_Print(root);
	if (!txt)
		rc = 1;
	else if (dm_write_file(out, txt, strlen(txt), &e) != DM_OK) {
		fprintf(stderr, "p4 ladder: %s\n", e.msg);
		rc = 1;
	}
	free(txt);
	cJSON_Delete(root);
	dm_static_free(st);
	dm_buf_free(&mb);
	return rc;
}

// #endregion
