#include "analysis.h"
#include "../../vendor/cjson/cJSON.h"
#include "util.h"
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define AN_HDR_BYTES 24u // "DMROWS01" then four u32: magic word, schema, record size, count
#define AN_MAGIC_WORD 0x31574f52u
#define AN_RAW_COST (DM_PAGE + 4u)
#define AN_RESERVOIR 2000000u
#define AN_CAT_MAX (DM_NPRED - 1) // every predictor but raw; raw is the implicit fallback
#define AN_MIN_LEAF 40
#define AN_MAX_DEPTH 7
#define AN_LC_REPS 3
#define AN_BLOCK 256
#define AN_BOOT_REPS 1000
#define AN_PATH 4096
#define AN_HASH_BYTES 32.0 // hash stored per non-zero page in a page-hash checkpoint
#define AN_Q_MAX 5         // workload quality is 0..5; anything else is unknown
#define AN_HI_Q 3          // headline figures use q >= 3
#define AN_NCHG 14         // changed-byte buckets: 0, 1, 2-3, 4-7, ..., 2048-4095, 4096
#define BIT(p) (1u << (p))
#define MASK_ALL ((1u << DM_NPRED) - 1u)
#define MASK_STD                                                                                   \
	(BIT(DM_P_ZERO) | BIT(DM_P_CONST) | BIT(DM_P_MODULE) | BIT(DM_P_STRIDE1) | BIT(DM_P_STRIDEC) | \
	 BIT(DM_P_UP) | BIT(DM_P_MED) | BIT(DM_P_W32) | BIT(DM_P_W64) | BIT(DM_P_ZSTD1) |              \
	 BIT(DM_P_RAW))
#define MASK_EXACT                                                                                 \
	(BIT(DM_P_ZERO) | BIT(DM_P_CONST) | BIT(DM_P_MODULE) | BIT(DM_P_TEMPORAL) | BIT(DM_P_LUT) |    \
	 BIT(DM_P_MATCH) | BIT(DM_P_RAW))
#define MASK_EXACT_STD (MASK_EXACT & MASK_STD)
// a fixed policy with no learned model: the exact tiers, then the cheaper of w32 and zstd-1, else
// raw
#define MASK_STAGED (MASK_EXACT | BIT(DM_P_W32) | BIT(DM_P_ZSTD1))
#define AN_NGAP 16 // fuel gaps between a fuel-ladder snapshot and its parent: 2^20 .. 2^35

static const char* const PRED_NAME[DM_NPRED] = {"zero",  "const", "module",  "temporal", "tdelta",
												"match", "lut",   "stride1", "stridec",  "up",
												"med",   "w32",   "w64",     "zstd1",    "raw"};

// #region shared helpers

// per-family sums over live rows (dead rows cost 4 in the report); ZSTD_ALL is over all rows
enum
{
	G_ZSTD_ALL,
	G_ZSTD_LIVE,
	G_EXACT_STD,
	G_EXACT_INC,
	G_ORACLE_STD,
	G_ORACLE_INC,
	G_SEL_STD,
	G_SEL_INC,
	G_TIER,
	G_STAGED,
	G_SEL_INC_FB,
	G_CAT_ORACLE,
	G_CAT_SEL = G_CAT_ORACLE + AN_CAT_MAX,
	G_N = G_CAT_SEL + AN_CAT_MAX
};
// expansion slots first, then one savings slot per catalog size
#define AN_NSLOT (G_N + AN_CAT_MAX)
// the slots that need a selector; the validation and frozen passes fill these
#define AN_SLOT_TREE G_SEL_STD

static const char* const LIVE_NAME[] = {"zstd1_all", "zstd1_live", "exact_std",
										"exact_inc", "oracle_std", "oracle_inc"};
static const char* const TREE_NAME[] = {"selector_std", "selector_inc", "tier_practical"};

// views: every row; corpus q >= 3; adapter (ladder 5) q >= 3; either at q >= 3; adapter rows by
// workload family (the family id of its entries is a workload family index); one per q level; and
// rows with unknown q
enum
{
	AN_V_ALL,
	AN_V_HI,
	AN_V_ADAPT,
	AN_V_COMB,
	AN_V_WFAM,
	AN_V_Q,
	AN_V_QU = AN_V_Q + AN_Q_MAX + 1,
	AN_VIEWS
};
#define AN_MAXV 5
#define AN_LADDER_ADAPT 5

static uint64_t rnd(uint64_t* s) {
	uint64_t z = (*s += 0x9e3779b97f4a7c15ull);
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	return z ^ (z >> 31);
}

static double minc(const uint16_t* c, uint32_t mask, int* arg) {
	double best = INFINITY;
	int b = -1;
	for (int p = 0; p < DM_NPRED; p++) {
		if (!(mask >> p & 1)) continue;
		if (c[p] < best) {
			best = c[p];
			b = p;
		}
	}
	if (arg) *arg = b;
	return best;
}

// copies the costs and pins raw to its fallback value
static void norm_cost(const dm_row* r, uint16_t c[DM_NPRED]) {
	for (int p = 0; p < DM_NPRED; p++) c[p] = r->cost[p] > AN_RAW_COST ? AN_RAW_COST : r->cost[p];
	c[DM_P_RAW] = AN_RAW_COST;
}

static int row_ok(const dm_row* r) {
	if (r->split > 2 || r->live > DM_PAGE) return 0;
	for (int k = 0; k < DM_NFEAT; k++)
		if (!isfinite(r->feat[k])) return 0;
	return 1;
}

static int cmp_double(const void* a, const void* b) {
	double x = *(const double*) a, y = *(const double*) b;
	return (x > y) - (x < y);
}

// the median sorts v in place; NaN when there is nothing to take it from
static double median_of(double* v, size_t n) {
	if (!n) return NAN;
	qsort(v, n, sizeof *v, cmp_double);
	return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

// open addressing over uint64 keys; a key's value is its insertion index
typedef struct hmap {
	uint64_t* key;
	uint32_t* slot; // index + 1, 0 = empty
	size_t cap, n;
} hmap;

static int hm_grow(hmap* h) {
	size_t nc = h->cap ? h->cap * 2 : 64;
	uint64_t* nk = malloc(nc * sizeof *nk);
	uint32_t* ns = calloc(nc, sizeof *ns);
	if (!nk || !ns) {
		free(nk);
		free(ns);
		return -1;
	}
	for (size_t i = 0; i < h->cap; i++) {
		if (!h->slot[i]) continue;
		size_t j = rnd(&(uint64_t){h->key[i]}) & (nc - 1);
		while (ns[j]) j = (j + 1) & (nc - 1);
		nk[j] = h->key[i];
		ns[j] = h->slot[i];
	}
	free(h->key);
	free(h->slot);
	h->key = nk;
	h->slot = ns;
	h->cap = nc;
	return 0;
}

// index of key; with add, a new key takes index n. -1 not found, -2 out of memory
static long hm_get(hmap* h, uint64_t key, int add, int* fresh) {
	if (fresh) *fresh = 0;
	if (h->cap) {
		size_t i = rnd(&(uint64_t){key}) & (h->cap - 1);
		while (h->slot[i]) {
			if (h->key[i] == key) return (long) h->slot[i] - 1;
			i = (i + 1) & (h->cap - 1);
		}
	}
	if (!add) return -1;
	if ((h->n + 1) * 2 > h->cap && hm_grow(h)) return -2;
	size_t i = rnd(&(uint64_t){key}) & (h->cap - 1);
	while (h->slot[i]) i = (i + 1) & (h->cap - 1);
	h->key[i] = key;
	h->slot[i] = (uint32_t) (h->n + 1);
	if (fresh) *fresh = 1;
	return (long) h->n++;
}

static void hm_free(hmap* h) {
	free(h->key);
	free(h->slot);
	memset(h, 0, sizeof *h);
}

// a figure's ratio: an expansion (raw / cost) or a savings fraction over live rows
typedef struct rq {
	int g;
	int frac;
} rq;

// one family, split and view: sums over its rows, and per-snapshot ratios for the figures
typedef struct fam {
	uint32_t id;
	uint8_t split, view;
	uint64_t rows, live, dead;
	double s[G_N];
	double sv[AN_NSLOT];   // sum over snapshots of each snapshot's ratio
	uint32_t sn[AN_NSLOT]; // snapshots whose ratio was defined
} fam;

// the sums of one snapshot's rows, written to its views when the file ends
typedef struct snapacc {
	fam f;
	uint32_t snap;
} snapacc;

// a family's class (toolchain group or domain): family id to an index into the names
typedef struct cls {
	hmap map;
	uint32_t* val;
	size_t cap;
	char** name;
	size_t n;
} cls;

// counters of one walk over the rows directory
typedef struct rdstat {
	uint64_t files, rows, bad_rows, short_files, partial_bytes, stale_files;
} rdstat;

// one snapshot's page-hash and derived bytes, for the checkpoint comparison
typedef struct ckacc {
	uint64_t snap, chain;
	int open, placed, root;
	uint64_t pages;
	double derived, pagehash;
} ckacc;

// the trees and catalog sets a pass applies; a missing tree or set is skipped
typedef struct model {
	dm_tree std, inc;
	dm_tree cat[AN_CAT_MAX];
	int have[AN_CAT_MAX];
	uint32_t mask[AN_CAT_MAX];
} model;

typedef struct an {
	rdstat io; // the first walk (the report's read counts)
	hmap fmap; // key view << 34 | family << 2 | split
	fam* fam;
	size_t nfam, capfam;
	dm_tsample* res;
	size_t nres, capres;
	uint64_t seen, rng;
	cls grp, dom; // keep/groups.tsv and keep/domains.tsv
	hmap smap;    // snapshot -> index into smed and sq (keep/snap_stats.jsonl)
	double* smed;
	int8_t* sq;   // workload quality per snapshot, -1 unknown
	uint8_t* sld; // ladder per snapshot, 0 when the stats line has none
	int32_t* swf; // workload family index per snapshot, -1 when it has none
	char** wfn;   // workload family names, indexed by swf
	size_t nwf;
	size_t scap;
	int have_stats;
	uint64_t stats_bad;
	snapacc sc; // the snapshot being read in pass one
	ckacc ck;
	hmap chmap;  // chain id -> index into chs
	double* chs; // per chain: page-hash, derived and raw bytes, root included
	double* ckx; // per snapshot with a parent: raw / derived
	size_t nckx, capckx, capch;
	double ck_inc[3];               // page-hash, derived and raw bytes of the increments alone
	uint64_t ck_roots, ck_unplaced; // roots priced; snapshots with no chain in the stats
	uint64_t *spar, *schn; // per stats line: parent (0 for a root), chain (0 when there is none)
	int64_t* sgap; // per stats line: fuel minus the parent's fuel on the fuel ladder, -1 otherwise
	uint64_t m8[AN_VIEWS][AN_NCHG];
	uint64_t m8gap[AN_NGAP][AN_NCHG];
	uint64_t vrows[AN_VIEWS];
	uint64_t arows[AN_VIEWS]; // the rows of each view that belong to adapter snapshots
	const char* pop;          // the population the rows directory holds, written beside each block
	uint64_t test_rows;       // split 2 rows read from disk and skipped
	int oom;
} an;

// #endregion

// #region families, views and classes

// index of the entry for (view, family, split), created when missing; -1 when out of memory
static long fam_ix(an* A, int view, uint32_t id, uint8_t split) {
	int fresh = 0;
	long ix = hm_get(&A->fmap, ((uint64_t) view << 34) | ((uint64_t) id << 2) | split, 1, &fresh);
	if (ix < 0) return -1;
	if (fresh) {
		if ((size_t) ix >= A->capfam) {
			size_t nc = A->capfam ? A->capfam * 2 : 256;
			fam* nf = realloc(A->fam, nc * sizeof *nf);
			if (!nf) return -1;
			A->fam = nf;
			A->capfam = nc;
		}
		memset(&A->fam[ix], 0, sizeof A->fam[ix]);
		A->fam[ix].id = id;
		A->fam[ix].split = split;
		A->fam[ix].view = (uint8_t) view;
		A->nfam++;
	}
	return ix;
}

static int in_set(const fam* f, int view, int split) {
	return f->view == view && (split < 0 ? f->split < 2 : f->split == split);
}

// what the views of one snapshot depend on, from its stats line
typedef struct sview {
	int q;       // workload quality, -1 unknown
	int adapter; // ladder 5
	long wf;     // workload family index, -1 when none
} sview;

// the views a snapshot belongs to: all rows; corpus or adapter at q >= 3, and either; the adapter's
// workload family; its own q level or unknown
static int views_of(const sview* s, int v[AN_MAXV]) {
	int n = 0;
	v[n++] = AN_V_ALL;
	if (s->q >= AN_HI_Q) {
		v[n++] = s->adapter ? AN_V_ADAPT : AN_V_HI;
		v[n++] = AN_V_COMB;
		if (s->adapter && s->wf >= 0) v[n++] = AN_V_WFAM;
	}
	v[n++] = s->q >= 0 ? AN_V_Q + s->q : AN_V_QU;
	return n;
}

// the family id a view keys its entries by: the workload family for the workload family view
static uint32_t view_id(const sview* s, int view, uint32_t family) {
	return view == AN_V_WFAM ? (uint32_t) s->wf : family;
}

static int cls_of(cls* c, uint32_t family) {
	long ix = hm_get(&c->map, family, 0, NULL);
	return ix < 0 ? -1 : (int) c->val[ix];
}

static void cls_free(cls* c) {
	hm_free(&c->map);
	free(c->val);
	for (size_t g = 0; g < c->n; g++) free(c->name[g]);
	free(c->name);
	memset(c, 0, sizeof *c);
}

// the ratio a figure names for one family's sums; slot indexes sv and sn in the same order
static void rq_pair(const fam* f, const rq* q, double* num, double* den) {
	if (q->frac) {
		double rl = (double) DM_PAGE * (double) f->live;
		*num = rl - f->s[q->g];
		*den = rl - f->s[G_ORACLE_INC];
		return;
	}
	*num = (double) DM_PAGE * (double) f->rows;
	*den = f->s[q->g] + (q->g == G_ZSTD_ALL ? 0.0 : 4.0 * (double) f->dead);
}

static size_t rq_slot(const rq* q) {
	return q->frac ? G_N + (size_t) (q->g - G_CAT_ORACLE) : (size_t) q->g;
}

static rq slot_rq(size_t t) {
	rq x = {(int) t, 0};
	if (t >= G_N) {
		x.g = G_CAT_ORACLE + (int) (t - G_N);
		x.frac = 1;
	}
	return x;
}

static void rq_name(const rq* q, char out[48]) {
	if (q->frac)
		snprintf(out, 48, "catalog_savings_k%d", q->g - G_CAT_ORACLE + 1);
	else if (q->g >= G_CAT_SEL)
		snprintf(out, 48, "catalog_selector_k%d", q->g - G_CAT_SEL + 1);
	else if (q->g >= G_CAT_ORACLE)
		snprintf(out, 48, "catalog_oracle_k%d", q->g - G_CAT_ORACLE + 1);
	else if (q->g <= G_ORACLE_INC)
		snprintf(out, 48, "%s", LIVE_NAME[q->g]);
	else
		snprintf(out, 48, "%s", TREE_NAME[q->g - G_SEL_STD]);
}

// #endregion

// #region reading the rows

typedef struct visitor {
	void* u;
	int (*row)(void* u, const dm_row* r);
	void (*end)(void* u);
} visitor;

static int cmp_name(const void* a, const void* b) {
	return strcmp(*(char* const*) a, *(char* const*) b);
}

static int read_file(const char* dir, const char* name, visitor* v, rdstat* st, dm_error* err) {
	char path[AN_PATH];
	snprintf(path, sizeof path, "%s/%s", dir, name);
	FILE* fp = fopen(path, "rb");
	if (!fp) return dm_err_set(err, DM_EIO, "cannot open %s", path);
	uint8_t hdr[AN_HDR_BYTES];
	if (fread(hdr, 1, sizeof hdr, fp) < sizeof hdr) {
		st->short_files++;
		fclose(fp);
		return DM_OK;
	}
	uint32_t w[4];
	memcpy(w, hdr + 8, sizeof w);
	// an older schema is waiting to be re-priced; skip it and count it
	if (!memcmp(hdr, "DMROWS01", 8) && w[0] == AN_MAGIC_WORD && w[1] < DM_SCHEMA &&
		w[2] == sizeof(dm_row)) {
		st->stale_files++;
		fclose(fp);
		return DM_OK;
	}
	if (memcmp(hdr, "DMROWS01", 8) || w[0] != AN_MAGIC_WORD || w[1] != DM_SCHEMA ||
		w[2] != sizeof(dm_row)) {
		fclose(fp);
		return dm_err_set(err, DM_EINVAL, "%s: not a schema %d rows file", path, DM_SCHEMA);
	}
	fseek(fp, 0, SEEK_END);
	long size = ftell(fp);
	fseek(fp, AN_HDR_BYTES, SEEK_SET);
	if (!w[3] && size > (long) AN_HDR_BYTES)
		st->partial_bytes += ((unsigned long long) size - AN_HDR_BYTES) % sizeof(dm_row);
	uint64_t left = w[3];
	dm_row buf[AN_BLOCK];
	for (;;) {
		if (w[3] && !left) break;
		size_t cnt = AN_BLOCK;
		if (w[3] && left < cnt) cnt = (size_t) left;
		size_t k = fread(buf, sizeof(dm_row), cnt, fp);
		for (size_t i = 0; i < k; i++) {
			st->rows++;
			if (!row_ok(&buf[i])) {
				st->bad_rows++;
				continue;
			}
			int rc = v->row ? v->row(v->u, &buf[i]) : DM_OK;
			if (rc) {
				fclose(fp);
				return rc;
			}
		}
		if (w[3]) left -= k;
		if (k < cnt) break;
	}
	fclose(fp);
	st->files++;
	if (v->end) v->end(v->u);
	return DM_OK;
}

static int read_rows(const char* dir, visitor* v, rdstat* st, dm_error* err) {
	DIR* d = opendir(dir);
	if (!d) return dm_err_set(err, DM_EIO, "cannot open %s", dir);
	char** names = NULL;
	size_t nn = 0, cap = 0;
	int rc = DM_OK;
	struct dirent* e;
	while ((e = readdir(d))) {
		size_t l = strlen(e->d_name);
		if (l < 5 || strcmp(e->d_name + l - 4, ".bin")) continue;
		if (nn == cap) {
			size_t nc = cap ? cap * 2 : 256;
			char** t = realloc(names, nc * sizeof *t);
			if (!t) {
				rc = DM_ENOMEM;
				break;
			}
			names = t;
			cap = nc;
		}
		names[nn] = strdup(e->d_name);
		if (!names[nn]) {
			rc = DM_ENOMEM;
			break;
		}
		nn++;
	}
	closedir(d);
	if (nn) qsort(names, nn, sizeof *names, cmp_name);
	for (size_t i = 0; i < nn && rc == DM_OK; i++) rc = read_file(dir, names[i], v, st, err);
	for (size_t i = 0; i < nn; i++) free(names[i]);
	free(names);
	if (rc == DM_ENOMEM) return dm_err_set(err, DM_ENOMEM, "reading rows: out of memory");
	return rc;
}

// workload quality from a stats line: an integer 0..5, anything else is unknown
static int8_t q_value(const cJSON* q) {
	if (!cJSON_IsNumber(q) || q->valuedouble < 0 || q->valuedouble > AN_Q_MAX) return -1;
	if (q->valuedouble != floor(q->valuedouble)) return -1;
	return (int8_t) q->valueint;
}

// a snapshot id or parent id from a stats line: a whole number from 0 up
static int id_ok(const cJSON* v) {
	return cJSON_IsNumber(v) && v->valuedouble >= 0 && v->valuedouble == floor(v->valuedouble);
}

// the index of a workload family name, added when new; -1 when out of memory
static int32_t wf_intern(an* A, const char* name) {
	for (size_t i = 0; i < A->nwf; i++)
		if (!strcmp(A->wfn[i], name)) return (int32_t) i;
	char** t = realloc(A->wfn, (A->nwf + 1) * sizeof *t);
	if (!t) return -1;
	A->wfn = t;
	A->wfn[A->nwf] = strdup(name);
	return A->wfn[A->nwf] ? (int32_t) A->nwf++ : -1;
}

static void load_stats(an* A, const char* path) {
	FILE* fp = fopen(path, "r");
	if (!fp) return;
	A->have_stats = 1;
	char* line = NULL;
	size_t cap = 0;
	while (getline(&line, &cap, fp) > 0) {
		cJSON* j = cJSON_Parse(line);
		cJSON* snap = j ? cJSON_GetObjectItemCaseSensitive(j, "snap") : NULL;
		cJSON* med = j ? cJSON_GetObjectItemCaseSensitive(j, "decode_ns_median") : NULL;
		cJSON* q = j ? cJSON_GetObjectItemCaseSensitive(j, "q") : NULL;
		cJSON* par = j ? cJSON_GetObjectItemCaseSensitive(j, "parent") : NULL;
		cJSON* chn = j ? cJSON_GetObjectItemCaseSensitive(j, "chain") : NULL;
		if (!cJSON_IsNumber(snap) || !cJSON_IsArray(med) || cJSON_GetArraySize(med) != DM_NPRED ||
			snap->valuedouble < 0) {
			A->stats_bad++;
			cJSON_Delete(j);
			continue;
		}
		long ix = hm_get(&A->smap, (uint64_t) snap->valuedouble, 1, NULL);
		if (ix < 0) {
			cJSON_Delete(j);
			break;
		}
		if ((size_t) ix >= A->scap) {
			size_t nc = A->scap ? A->scap * 2 : 1024;
			double* ns = realloc(A->smed, nc * DM_NPRED * sizeof *ns);
			if (!ns) {
				cJSON_Delete(j);
				break;
			}
			A->smed = ns;
			int8_t* nq = realloc(A->sq, nc * sizeof *nq);
			if (!nq) {
				cJSON_Delete(j);
				break;
			}
			A->sq = nq;
			uint64_t* np = realloc(A->spar, nc * sizeof *np);
			if (!np) {
				cJSON_Delete(j);
				break;
			}
			A->spar = np;
			uint64_t* nk = realloc(A->schn, nc * sizeof *nk);
			if (!nk) {
				cJSON_Delete(j);
				break;
			}
			A->schn = nk;
			int64_t* ng = realloc(A->sgap, nc * sizeof *ng);
			if (!ng) {
				cJSON_Delete(j);
				break;
			}
			A->sgap = ng;
			uint8_t* nl = realloc(A->sld, nc * sizeof *nl);
			if (!nl) {
				cJSON_Delete(j);
				break;
			}
			A->sld = nl;
			int32_t* nw = realloc(A->swf, nc * sizeof *nw);
			if (!nw) {
				cJSON_Delete(j);
				break;
			}
			A->swf = nw;
			A->scap = nc;
		}
		for (int p = 0; p < DM_NPRED; p++)
			A->smed[ix * DM_NPRED + p] = cJSON_GetArrayItem(med, p)->valuedouble;
		A->sq[ix] = q_value(q);
		int placed = id_ok(par) && id_ok(chn) && chn->valuedouble >= 1;
		A->spar[ix] = placed ? (uint64_t) par->valuedouble : 0;
		A->schn[ix] = placed ? (uint64_t) chn->valuedouble : 0;
		cJSON* gap = j ? cJSON_GetObjectItemCaseSensitive(j, "fuel_gap") : NULL;
		A->sgap[ix] = cJSON_IsNumber(gap) && gap->valuedouble > 0 ? (int64_t) gap->valuedouble : -1;
		cJSON* ld = cJSON_GetObjectItemCaseSensitive(j, "ladder");
		cJSON* wf = cJSON_GetObjectItemCaseSensitive(j, "wfamily");
		A->sld[ix] = id_ok(ld) && ld->valuedouble < 256 ? (uint8_t) ld->valueint : 0;
		A->swf[ix] = -1;
		if (A->sld[ix] == AN_LADDER_ADAPT && cJSON_IsString(wf) && *wf->valuestring)
			A->swf[ix] = wf_intern(A, wf->valuestring);
		cJSON_Delete(j);
	}
	free(line);
	fclose(fp);
}

// one "key<TAB>name" line per family; a missing file leaves the map empty
static void load_classes(cls* c, const char* path) {
	FILE* fp = fopen(path, "r");
	if (!fp) return;
	char* line = NULL;
	size_t cap = 0;
	while (getline(&line, &cap, fp) > 0) {
		char* end = NULL;
		unsigned long long id = strtoull(line, &end, 10);
		if (end == line || *end != '\t') continue;
		char* name = end + 1;
		name[strcspn(name, "\r\n")] = 0;
		if (!*name) continue;
		size_t gi = 0;
		while (gi < c->n && strcmp(c->name[gi], name)) gi++;
		if (gi == c->n) {
			char** t = realloc(c->name, (c->n + 1) * sizeof *t);
			if (!t) break;
			c->name = t;
			c->name[c->n] = strdup(name);
			if (!c->name[c->n]) break;
			c->n++;
		}
		long ix = hm_get(&c->map, id, 1, NULL);
		if (ix < 0) break;
		if ((size_t) ix >= c->cap) {
			size_t nc = c->cap ? c->cap * 2 : 256;
			uint32_t* nv = realloc(c->val, nc * sizeof *nv);
			if (!nv) break;
			c->val = nv;
			c->cap = nc;
		}
		c->val[ix] = (uint32_t) gi;
	}
	free(line);
	fclose(fp);
}

// #endregion

// #region aggregates and models

static void add_base(fam* f, const dm_row* r, const uint16_t* c) {
	f->rows++;
	double z = c[DM_P_ZSTD1];
	f->s[G_ZSTD_ALL] += z;
	if (!r->live) {
		f->dead++;
		return;
	}
	f->live++;
	f->s[G_ZSTD_LIVE] += z;
	f->s[G_EXACT_STD] += minc(c, MASK_EXACT_STD, NULL);
	f->s[G_EXACT_INC] += minc(c, MASK_EXACT, NULL);
	f->s[G_ORACLE_STD] += minc(c, MASK_STD, NULL);
	f->s[G_ORACLE_INC] += minc(c, MASK_ALL, NULL);
	f->s[G_STAGED] += minc(c, MASK_STAGED, NULL);
}

static void add_tree(fam* f, const dm_row* r, const uint16_t* c, const model* m) {
	if (m->std.n) f->s[G_SEL_STD] += c[dm_tree_predict(&m->std, r->feat)];
	if (m->inc.n) {
		int pi = dm_tree_predict(&m->inc, r->feat);
		int changed = r->changed != 0 && r->changed != 0xFFFF;
		f->s[G_SEL_INC] += c[pi];
		// a pick the page cannot use (no parent for temporal, say) costs raw; a runtime would fall
		// back
		f->s[G_SEL_INC_FB] += c[pi] >= AN_RAW_COST ? minc(c, MASK_STAGED, NULL) : c[pi];
		f->s[G_TIER] += changed ? AN_RAW_COST : c[pi];
	}
	for (int k = 0; k < AN_CAT_MAX; k++) {
		if (!m->have[k]) continue;
		f->s[G_CAT_ORACLE + k] += minc(c, m->mask[k], NULL);
		if (m->cat[k].n) f->s[G_CAT_SEL + k] += c[dm_tree_predict(&m->cat[k], r->feat)];
	}
}

static uint32_t catalog_mask(const int order[], int k) {
	uint32_t m = BIT(DM_P_RAW);
	for (int i = 0; i < k; i++) m |= BIT(order[i]);
	return m;
}

static sview sview_of(an* A, uint32_t snap) {
	long ix = A->have_stats ? hm_get(&A->smap, snap, 0, NULL) : -1;
	sview s = {-1, 0, -1};
	if (ix < 0) return s;
	s.q = A->sq[ix];
	s.adapter = A->sld[ix] == AN_LADDER_ADAPT;
	s.wf = A->swf[ix];
	return s;
}

// adds one row to the snapshot's sums; m is NULL where no selector exists yet
static void snapacc_row(snapacc* s, const dm_row* r, const uint16_t* c, const model* m) {
	if (!s->f.rows) {
		s->f.id = r->family;
		s->f.split = r->split;
		s->snap = r->snap_id;
	}
	add_base(&s->f, r, c);
	if (m && r->live) add_tree(&s->f, r, c, m);
}

// writes the snapshot's ratio for each slot in [lo, hi) into each of its views
static void snap_flush(an* A, snapacc* s, size_t lo, size_t hi) {
	if (!s->f.rows) return;
	int v[AN_MAXV];
	sview sv = sview_of(A, s->snap);
	int n = views_of(&sv, v);
	for (int i = 0; i < n && !A->oom; i++) {
		long ix = fam_ix(A, v[i], view_id(&sv, v[i], s->f.id), s->f.split);
		if (ix < 0) {
			A->oom = 1;
			break;
		}
		fam* f = &A->fam[ix];
		for (size_t t = lo; t < hi; t++) {
			rq x = slot_rq(t);
			double num, den;
			rq_pair(&s->f, &x, &num, &den);
			double e = num / den;
			if (!isfinite(e)) continue;
			f->sv[t] += e;
			f->sn[t]++;
		}
	}
	memset(s, 0, sizeof *s);
}

// changed-byte bucket: 0 for 0, else the bit length of k, clamped to the last bucket
static int chg_bucket(unsigned k) {
	int b = 0;
	while (k) {
		b++;
		k >>= 1;
	}
	return b < AN_NCHG ? b : AN_NCHG - 1;
}

static void chg_label(int b, char out[16]) {
	if (b == 0)
		snprintf(out, 16, "0");
	else if (b == 1)
		snprintf(out, 16, "1");
	else if (b == AN_NCHG - 1)
		snprintf(out, 16, "4096");
	else
		snprintf(out, 16, "%u-%u", 1u << (b - 1), (1u << b) - 1);
}

static int grow_chains(an* A, size_t need) {
	if (need <= A->capch) return 1;
	size_t nc = A->capch ? A->capch * 2 : 1024;
	while (nc < need) nc *= 2;
	double* nv = realloc(A->chs, nc * 3 * sizeof *nv);
	if (!nv) return 0;
	A->chs = nv;
	A->capch = nc;
	return 1;
}

// closes the open snapshot: its sums join its chain, and the increments too when it has a parent
static void ck_flush(an* A) {
	ckacc* k = &A->ck;
	if (!k->placed || !k->pages) {
		memset(k, 0, sizeof *k);
		return;
	}
	double raw = (double) DM_PAGE * (double) k->pages;
	if (k->root) {
		A->ck_roots++;
	}
	else {
		if (A->nckx == A->capckx) {
			size_t nc = A->capckx ? A->capckx * 2 : 1024;
			double* nv = realloc(A->ckx, nc * sizeof *nv);
			if (!nv) {
				A->oom = 1;
				memset(k, 0, sizeof *k);
				return;
			}
			A->ckx = nv;
			A->capckx = nc;
		}
		A->ckx[A->nckx++] = raw / k->derived;
		A->ck_inc[0] += k->pagehash;
		A->ck_inc[1] += k->derived;
		A->ck_inc[2] += raw;
	}
	int fresh = 0;
	long ix = hm_get(&A->chmap, k->chain, 1, &fresh);
	if (ix < 0 || !grow_chains(A, (size_t) ix + 1)) {
		A->oom = 1;
	}
	else {
		double* ch = A->chs + 3 * (size_t) ix;
		if (fresh) memset(ch, 0, 3 * sizeof *ch);
		ch[0] += k->pagehash;
		ch[1] += k->derived;
		ch[2] += raw;
	}
	memset(k, 0, sizeof *k);
}

// opens a snapshot's sums; one with no chain in the stats is counted and left out
static void ck_begin(an* A, uint64_t snap) {
	ck_flush(A);
	ckacc* k = &A->ck;
	k->snap = snap;
	k->open = 1;
	long ix = A->have_stats ? hm_get(&A->smap, snap, 0, NULL) : -1;
	if (ix < 0 || !A->schn[ix]) {
		A->ck_unplaced++;
		return;
	}
	k->placed = 1;
	k->chain = A->schn[ix];
	k->root = A->spar[ix] == 0;
}

// roots store every non-zero page whole; children store only the changed pages whole
static void ck_row(an* A, const dm_row* r, const uint16_t c[DM_NPRED]) {
	if (!A->ck.open || r->snap_id != A->ck.snap) ck_begin(A, r->snap_id);
	ckacc* k = &A->ck;
	if (!k->placed || (!k->root && r->changed == 0xFFFF)) return;
	int zero = r->live && c[DM_P_ZERO] == 4;
	k->pages++;
	k->derived += r->live ? minc(c, MASK_ALL, NULL) : 4.0;
	if (!zero) k->pagehash += AN_HASH_BYTES + (k->root || r->changed ? DM_PAGE : 0);
}

// #endregion

// #region the reservoir and the catalog order

static void reservoir_add(an* A, const dm_row* r, const uint16_t* c) {
	A->seen++;
	dm_tsample* s;
	if (A->nres < A->capres) {
		s = &A->res[A->nres++];
	}
	else {
		uint64_t j = rnd(&A->rng) % A->seen;
		if (j >= A->capres) return;
		s = &A->res[j];
	}
	s->family = r->family;
	memcpy(s->feat, r->feat, sizeof s->feat);
	memcpy(s->cost, c, sizeof s->cost);
}

// the row's views; the entries are indexes, so a later allocation cannot move them
static int row_views(an* A, const dm_row* r, const sview* sv, int v[AN_MAXV], long ix[AN_MAXV]) {
	int n = views_of(sv, v);
	for (int i = 0; i < n; i++) {
		ix[i] = fam_ix(A, v[i], view_id(sv, v[i], r->family), r->split);
		if (ix[i] < 0) return -1;
	}
	return n;
}

static int p1_row(void* u, const dm_row* r) {
	an* A = u;
	if (r->split == 2) {
		A->test_rows++;
		return DM_OK;
	}
	uint16_t c[DM_NPRED];
	norm_cost(r, c);
	int v[AN_MAXV];
	long ix[AN_MAXV];
	sview sv = sview_of(A, r->snap_id);
	int n = row_views(A, r, &sv, v, ix);
	if (n < 0) return DM_ENOMEM;
	for (int i = 0; i < n; i++) {
		add_base(&A->fam[ix[i]], r, c);
		A->vrows[v[i]]++;
		A->arows[v[i]] += sv.adapter;
	}
	if (r->split == 0 && r->live) reservoir_add(A, r, c);
	snapacc_row(&A->sc, r, c, NULL);
	if (r->changed != 0xFFFF) {
		int b = chg_bucket(r->changed);
		for (int i = 0; i < n; i++) A->m8[v[i]][b]++;
		// the same histogram by snapshot interval: does all-or-nothing hold at every fuel gap?
		long sx = A->have_stats ? hm_get(&A->smap, r->snap_id, 0, NULL) : -1;
		if (sx >= 0 && A->sgap[sx] > 0) {
			int g = 63 - __builtin_clzll((unsigned long long) A->sgap[sx]) - 20;
			A->m8gap[g < 0 ? 0 : g >= AN_NGAP ? AN_NGAP - 1 : g][b]++;
		}
	}
	ck_row(A, r, c);
	return DM_OK;
}

static void p1_end(void* u) {
	an* A = u;
	snap_flush(A, &A->sc, 0, AN_SLOT_TREE);
	ck_flush(A);
}

// greedy forward selection on the reservoir: order[k] is the predictor catalog k+1 adds
static void greedy_order(const an* A, int order[AN_CAT_MAX]) {
	uint16_t* cur = malloc(A->nres * sizeof *cur);
	if (!cur) {
		for (int k = 0; k < AN_CAT_MAX; k++) order[k] = k;
		return;
	}
	for (size_t i = 0; i < A->nres; i++) cur[i] = AN_RAW_COST;
	uint32_t used = 0;
	for (int k = 0; k < AN_CAT_MAX; k++) {
		int best = -1;
		uint64_t bsum = UINT64_MAX;
		for (int p = 0; p < AN_CAT_MAX; p++) {
			if (used >> p & 1) continue;
			uint64_t sum = 0;
			for (size_t i = 0; i < A->nres; i++) {
				uint16_t v = A->res[i].cost[p];
				sum += v < cur[i] ? v : cur[i];
			}
			if (sum < bsum) {
				bsum = sum;
				best = p;
			}
		}
		order[k] = best;
		used |= BIT(best);
		for (size_t i = 0; i < A->nres; i++) {
			uint16_t v = A->res[i].cost[best];
			if (v < cur[i]) cur[i] = v;
		}
	}
	free(cur);
}

// #endregion

// #region output helpers

static void jnum(dm_buf* o, double v) {
	if (isfinite(v))
		dm_buf_printf(o, "%.10g", v);
	else
		dm_buf_put(o, "null", 4);
}

static void js(dm_buf* o, const char* s) {
	dm_buf_put(o, "\"", 1);
	for (; *s; s++) {
		unsigned char ch = (unsigned char) *s;
		if (ch == '"' || ch == '\\')
			dm_buf_printf(o, "\\%c", ch);
		else if (ch < 0x20)
			dm_buf_printf(o, "\\u%04x", ch);
		else
			dm_buf_put(o, s, 1);
	}
	dm_buf_put(o, "\"", 1);
}

// the ratio over families of one view and split: the expansion or savings the figure names
static double point_of(const an* A, const rq* q, int view, int split) {
	double sn = 0, sd = 0;
	for (size_t i = 0; i < A->nfam; i++) {
		if (!in_set(&A->fam[i], view, split)) continue;
		double n, d;
		rq_pair(&A->fam[i], q, &n, &d);
		sn += n;
		sd += d;
	}
	return sn / sd;
}

static size_t count_families(const an* A, int view) {
	hmap h = {0};
	for (size_t i = 0; i < A->nfam; i++) {
		if (A->fam[i].view != view || A->fam[i].split > 1) continue;
		if (hm_get(&h, A->fam[i].id, 1, NULL) == -2) break;
	}
	size_t n = h.n;
	hm_free(&h);
	return n;
}

static const char POP_REAL[] = "corpus runs (ladders 0-3) and adapter runs (ladder 5); validation "
							   "group, instantiate images and the test split excluded";
static const char POP_SYN[] =
	"synthetic modules; validation group, instantiate images and the test "
	"split excluded";

// writes "key": "what; the population of the rows directory"; what has no quote or backslash
static void put_pop(dm_buf* o, const an* A, const char* key, const char* what) {
	dm_buf_printf(o, "\"%s\": \"%s; %s\"", key, what, A->pop);
}

// writes the changed-byte histogram of one view: pages with a parent, by bucket
static void put_m8(dm_buf* o, const uint64_t h[AN_NCHG], const an* pop_of) {
	uint64_t pages = 0;
	for (int b = 0; b < AN_NCHG; b++) pages += h[b];
	dm_buf_printf(o, "{\"pages\": %llu, ", (unsigned long long) pages);
	if (pop_of) {
		put_pop(o, pop_of, "population", "pages with a parent, every row of the all view");
		dm_buf_printf(o, ", ");
	}
	dm_buf_printf(o, "\"buckets\": {");
	for (int b = 0; b < AN_NCHG; b++) {
		char label[16];
		chg_label(b, label);
		dm_buf_printf(o, "%s", b ? ", " : "");
		js(o, label);
		dm_buf_printf(o, ": %llu", (unsigned long long) h[b]);
	}
	dm_buf_printf(o, "}}");
}

// #endregion

// #region bootstrap and the five aggregations

// the five aggregations of one figure: byte-weighted (the value), then snapshot-, family-,
// domain-weighted and the mean of the worst tenth of families
enum
{
	AG_BYTE,
	AG_SNAP,
	AG_FAMILY,
	AG_DOMAIN,
	AG_DECILE,
	AG_N
};
static const char* const AG_NAME[AG_N] = {"byte", "snapshot", "family", "domain", "worst_decile"};

typedef struct agg {
	double value, lo, hi;
	size_t units;
	size_t domains;  // AG_DOMAIN: domain names in keep/domains.tsv
	size_t unmapped; // AG_DOMAIN: families of the view with no domain
} agg;

// a bootstrap unit: a family, with num and den its sums (or its snapshot sums), v their ratio
typedef struct unit {
	double num, den, v;
	int dom;
} unit;

typedef struct astat {
	int mode;
	size_t n; // units
	size_t k; // AG_DECILE: the size of the worst tenth
	const unit* u;
	size_t ndom;
	double *dn, *dd, *dc; // AG_DOMAIN scratch
	const size_t*
		dstart; // AG_DOMAIN: the units are sorted by domain; domain d is [dstart[d], dstart[d+1])
} astat;

// the statistic for one set of draws; cnt[i] is how often unit i was drawn
static double ag_stat(const astat* a, const uint32_t* cnt) {
	double sn = 0, sd = 0;
	switch (a->mode) {
		case AG_BYTE:
		case AG_SNAP:
			for (size_t i = 0; i < a->n; i++) {
				sn += cnt[i] * a->u[i].num;
				sd += cnt[i] * a->u[i].den;
			}
			return sn / sd;
		case AG_FAMILY:
			for (size_t i = 0; i < a->n; i++) {
				sn += cnt[i] * a->u[i].v;
				sd += cnt[i];
			}
			return sn / sd;
		case AG_DOMAIN: {
			memset(a->dn, 0, a->ndom * sizeof *a->dn);
			memset(a->dd, 0, a->ndom * sizeof *a->dd);
			memset(a->dc, 0, a->ndom * sizeof *a->dc);
			for (size_t i = 0; i < a->n; i++) {
				size_t d = (size_t) a->u[i].dom;
				a->dn[d] += cnt[i] * a->u[i].num;
				a->dd[d] += cnt[i] * a->u[i].den;
				a->dc[d] += cnt[i];
			}
			size_t m = 0;
			for (size_t d = 0; d < a->ndom; d++) {
				if (a->dc[d] == 0 || a->dd[d] == 0) continue;
				sn += a->dn[d] / a->dd[d];
				m++;
			}
			return m ? sn / (double) m : NAN;
		}
		default: {
			// AG_DECILE: the units are sorted by v, so the first k draws are the worst
			size_t need = a->k;
			for (size_t i = 0; i < a->n && need; i++) {
				size_t t = cnt[i] < need ? cnt[i] : need;
				sn += (double) t * a->u[i].v;
				need -= t;
			}
			return sn / (double) a->k;
		}
	}
}

// percentile bootstrap over units: each replicate draws n units with replacement; the domain
// aggregate draws inside each domain, so every domain is in every replicate
static int boot_units(astat* a, uint64_t seed, int reps, double* lo, double* hi) {
	size_t n = a->n;
	uint32_t* cnt = malloc(n * sizeof *cnt);
	double* vals = malloc((size_t) reps * sizeof *vals);
	if (!cnt || !vals) {
		free(cnt);
		free(vals);
		return DM_ENOMEM;
	}
	uint64_t st = seed;
	for (int b = 0; b < reps; b++) {
		memset(cnt, 0, n * sizeof *cnt);
		if (a->dstart) {
			for (size_t d = 0; d < a->ndom; d++) {
				size_t s = a->dstart[d], k = a->dstart[d + 1] - s;
				for (size_t j = 0; j < k; j++) cnt[s + rnd(&st) % k]++;
			}
		}
		else {
			for (size_t d = 0; d < n; d++) cnt[rnd(&st) % n]++;
		}
		vals[b] = ag_stat(a, cnt);
	}
	qsort(vals, (size_t) reps, sizeof *vals, cmp_double);
	*lo = vals[(size_t) (0.025 * reps)];
	*hi = vals[(size_t) ceil(0.975 * reps) - 1];
	free(cnt);
	free(vals);
	return DM_OK;
}

// percentile bootstrap over families; num and den are nfam x nr, row-major; ratio = sum num / sum
// den
int dm_boot_ci(
	size_t nfam, size_t nr, const double* num, const double* den, uint64_t seed, int reps,
	double* lo, double* hi
) {
	if (!nfam || !nr || reps < 2) return DM_EINVAL;
	unit* u = malloc(nfam * sizeof *u);
	if (!u) return DM_ENOMEM;
	int rc = DM_OK;
	for (size_t r = 0; r < nr && rc == DM_OK; r++) {
		for (size_t i = 0; i < nfam; i++) {
			u[i].num = num[i * nr + r];
			u[i].den = den[i * nr + r];
		}
		astat a = {.mode = AG_BYTE, .n = nfam, .u = u};
		rc = boot_units(&a, seed, reps, &lo[r], &hi[r]);
	}
	free(u);
	return rc;
}

static int cmp_unit(const void* a, const void* b) {
	double x = ((const unit*) a)->v, y = ((const unit*) b)->v;
	return (x > y) - (x < y);
}

// by domain, then by ratio, so a bootstrap over a sorted run of units reproduces
static int cmp_unit_dom(const void* a, const void* b) {
	const unit *x = a, *y = b;
	if (x->dom != y->dom) return x->dom < y->dom ? -1 : 1;
	return (x->v > y->v) - (x->v < y->v);
}

// the five aggregations of one figure over the families of one view and split
static int agg_rq(an* A, int view, const rq* x, int split, uint64_t seed, agg g[AG_N]) {
	size_t nf = A->nfam ? A->nfam : 1;
	unit* u = malloc(nf * sizeof *u);
	uint32_t* cnt = malloc(nf * sizeof *cnt);
	if (!u || !cnt) {
		free(u);
		free(cnt);
		return DM_ENOMEM;
	}
	size_t slot = rq_slot(x);
	int rc = DM_OK;
	for (int m = 0; m < AG_N && rc == DM_OK; m++) {
		agg* o = &g[m];
		memset(o, 0, sizeof *o);
		o->value = o->lo = o->hi = NAN;
		size_t n = 0;
		for (size_t i = 0; i < A->nfam; i++) {
			const fam* f = &A->fam[i];
			if (!in_set(f, view, split)) continue;
			unit t;
			if (m == AG_SNAP) {
				t.num = f->sv[slot];
				t.den = f->sn[slot];
			}
			else {
				rq_pair(f, x, &t.num, &t.den);
			}
			t.v = t.num / t.den;
			t.dom = view == AN_V_WFAM ? -1 : cls_of(&A->dom, f->id);
			if (m == AG_DOMAIN && t.dom < 0) {
				o->unmapped++;
				continue;
			}
			if (m == AG_BYTE || m == AG_SNAP) {
				u[n++] = t;
				continue;
			}
			if (t.den == 0 || !isfinite(t.v)) continue;
			u[n++] = t;
		}
		o->units = n;
		o->domains = A->dom.n;
		if (!n) continue;
		astat a = {.mode = m, .n = n, .u = u, .ndom = A->dom.n};
		if (m == AG_DECILE) {
			qsort(u, n, sizeof *u, cmp_unit);
			a.k = (n + 9) / 10;
		}
		size_t* ds = NULL;
		if (m == AG_DOMAIN) {
			a.dn = malloc(a.ndom * sizeof *a.dn);
			a.dd = malloc(a.ndom * sizeof *a.dd);
			a.dc = malloc(a.ndom * sizeof *a.dc);
			ds = calloc(a.ndom + 1, sizeof *ds);
			qsort(u, n, sizeof *u, cmp_unit_dom);
			for (size_t i = 0; ds && i < n; i++) ds[(size_t) u[i].dom + 1]++;
			for (size_t d = 0; ds && d < a.ndom; d++) ds[d + 1] += ds[d];
			a.dstart = ds;
		}
		if (m == AG_DOMAIN && (!a.dn || !a.dd || !a.dc || !ds)) {
			rc = DM_ENOMEM;
		}
		else {
			for (size_t i = 0; i < n; i++) cnt[i] = 1;
			o->value = ag_stat(&a, cnt);
			rc = boot_units(&a, seed ^ ((uint64_t) m << 40), AN_BOOT_REPS, &o->lo, &o->hi);
		}
		free(a.dn);
		free(a.dd);
		free(a.dc);
		free(ds);
	}
	free(u);
	free(cnt);
	return rc;
}

static void put_agg(dm_buf* o, const agg* g, int domain) {
	dm_buf_printf(o, "{\"value\": ");
	jnum(o, g->value);
	dm_buf_printf(o, ", \"lo\": ");
	jnum(o, g->lo);
	dm_buf_printf(o, ", \"hi\": ");
	jnum(o, g->hi);
	dm_buf_printf(o, ", \"units\": %zu", g->units);
	if (domain)
		dm_buf_printf(o, ", \"domains\": %zu, \"unmapped_families\": %zu", g->domains, g->unmapped);
	dm_buf_printf(o, "}");
}

// writes one array of figures; each figure has its byte-weighted value and four more
static int emit_block(
	dm_buf* o, an* A, int view, const rq* list, size_t nl, int split, uint64_t seed, dm_error* err
) {
	dm_buf_printf(o, "[");
	for (size_t r = 0; r < nl; r++) {
		agg g[AG_N];
		int rc = agg_rq(A, view, &list[r], split, seed, g);
		if (rc) return dm_err_set(err, rc, "analysis: out of memory");
		char name[48];
		rq_name(&list[r], name);
		dm_buf_printf(o, "%s\n   {\"regime\": ", r ? "," : "");
		js(o, name);
		dm_buf_printf(o, ", \"weighting\": \"byte\", \"value\": ");
		jnum(o, g[AG_BYTE].value);
		dm_buf_printf(o, ", \"lo\": ");
		jnum(o, g[AG_BYTE].lo);
		dm_buf_printf(o, ", \"hi\": ");
		jnum(o, g[AG_BYTE].hi);
		dm_buf_printf(o, ", \"aggregates\": {");
		for (int m = AG_SNAP; m < AG_N; m++) {
			dm_buf_printf(o, "%s\"%s\": ", m > AG_SNAP ? ", " : "", AG_NAME[m]);
			if (m == AG_DOMAIN && view == AN_V_WFAM) {
				dm_buf_printf(o, "\"not measured: workload families have no domain map\"");
				continue;
			}
			if (m == AG_DOMAIN && !A->dom.n) {
				dm_buf_printf(o, "\"not measured: keep/domains.tsv is absent\"");
				continue;
			}
			put_agg(o, &g[m], m == AG_DOMAIN);
		}
		dm_buf_printf(o, "}}");
	}
	dm_buf_printf(o, "]");
	return DM_OK;
}

// #endregion

// #region validation pass

typedef struct p2 {
	an* A;
	const model* M;
	size_t nlc;
	const dm_tree* lc;
	double* lc_sum;
	double oracle_sum;
	size_t ng;
	const int* sh_ok;
	const dm_tree* sh;
	double *sh_sum, *sh_orc;
	uint64_t* sh_n;
	uint32_t snap;
	uint64_t file_rows, live_rows;
	uint64_t fcnt[AN_CAT_MAX][DM_NPRED];
	double fbytes[AN_CAT_MAX];
	double pbytes[AN_CAT_MAX], pns[AN_CAT_MAX];
	uint64_t ppages[AN_CAT_MAX], snaps_ok, snaps_missing;
	snapacc sc;
} p2;

static int p2_row(void* u, const dm_row* r) {
	p2* P = u;
	if (r->split != 1) return DM_OK;
	uint16_t c[DM_NPRED];
	norm_cost(r, c);
	snapacc_row(&P->sc, r, c, P->M);
	if (!r->live) return DM_OK;
	int v[AN_MAXV];
	long ix[AN_MAXV];
	sview sv = sview_of(P->A, r->snap_id);
	int n = row_views(P->A, r, &sv, v, ix);
	if (n < 0) return DM_ENOMEM;
	for (int i = 0; i < n; i++) add_tree(&P->A->fam[ix[i]], r, c, P->M);
	P->live_rows++;
	P->file_rows++;
	P->snap = r->snap_id;
	P->oracle_sum += minc(c, MASK_STD, NULL);
	for (size_t t = 0; t < P->nlc; t++) P->lc_sum[t] += c[dm_tree_predict(&P->lc[t], r->feat)];
	int g = cls_of(&P->A->grp, r->family);
	for (size_t s = 0; g >= 0 && s < P->ng; s++) {
		if (!P->sh_ok[s] || (size_t) g == s) continue;
		P->sh_sum[s] += c[dm_tree_predict(&P->sh[s], r->feat)];
		P->sh_orc[s] += minc(c, MASK_STD, NULL);
		P->sh_n[s]++;
	}
	for (int k = 0; k < AN_CAT_MAX; k++) {
		if (!P->M->have[k]) continue;
		int arg = -1;
		P->fbytes[k] += minc(c, P->M->mask[k], &arg);
		P->fcnt[k][arg]++;
	}
	return DM_OK;
}

// one file is one snapshot: its pages are priced with that snapshot's decode medians
static void p2_end(void* u) {
	p2* P = u;
	snap_flush(P->A, &P->sc, AN_SLOT_TREE, AN_NSLOT);
	if (!P->file_rows) return;
	long ix = P->A->have_stats ? hm_get(&P->A->smap, P->snap, 0, NULL) : -1;
	if (ix < 0) {
		P->snaps_missing++;
	}
	else {
		const double* med = P->A->smed + (size_t) ix * DM_NPRED;
		P->snaps_ok++;
		for (int k = 0; k < AN_CAT_MAX; k++) {
			for (int p = 0; p < DM_NPRED; p++) {
				P->pns[k] += (double) P->fcnt[k][p] * med[p];
				P->ppages[k] += P->fcnt[k][p];
			}
			P->pbytes[k] += P->fbytes[k];
		}
	}
	memset(P->fcnt, 0, sizeof P->fcnt);
	memset(P->fbytes, 0, sizeof P->fbytes);
	P->file_rows = 0;
}

typedef struct ftx {
	an* A;
	const model* M;
	hmap* mx;    // mixed families, left out of the test split
	hmap* mseen; // the mixed families that have test rows
	uint64_t mrows;
	snapacc sc;
} ftx;

static int ft_row(void* u, const dm_row* r) {
	ftx* X = u;
	if (r->split != 2) return DM_OK;
	if (hm_get(X->mx, r->family, 0, NULL) >= 0) {
		X->mrows++;
		return hm_get(X->mseen, r->family, 1, NULL) == -2 ? DM_ENOMEM : DM_OK;
	}
	uint16_t c[DM_NPRED];
	norm_cost(r, c);
	int v[AN_MAXV];
	long ix[AN_MAXV];
	sview sv = {-1, 0, -1};
	int n = row_views(X->A, r, &sv, v, ix);
	if (n < 0) return DM_ENOMEM;
	for (int i = 0; i < n; i++) {
		add_base(&X->A->fam[ix[i]], r, c);
		if (r->live) add_tree(&X->A->fam[ix[i]], r, c, X->M);
	}
	snapacc_row(&X->sc, r, c, X->M);
	return DM_OK;
}

static void ft_end(void* u) {
	ftx* X = u;
	snap_flush(X->A, &X->sc, 0, AN_NSLOT);
}

// #endregion

// #region mixed families and the instantiate image

static void put_reads(dm_buf* o, const rdstat* io, uint64_t stats_bad);

// one family id per line; a missing or empty file lists none, and a malformed line refuses
static int load_mixed(const char* path, hmap* m, dm_error* err) {
	if (access(path, F_OK)) return DM_OK;
	dm_buf b = {0};
	int rc = dm_read_file(path, &b, 1u << 20, err);
	const char* p = rc || !b.p ? "" : (const char*) b.p;
	for (;;) {
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
		if (!*p) break;
		char* end = NULL;
		unsigned long long id = strtoull(p, &end, 10);
		while (*end == ' ' || *end == '\t' || *end == '\r') end++;
		if (*p < '0' || *p > '9' || id > UINT32_MAX || (*end && *end != '\n')) {
			rc = dm_err_set(err, DM_EINVAL, "%s: not a family id", path);
			break;
		}
		if (hm_get(m, id, 1, NULL) == -2) {
			rc = dm_err_set(err, DM_ENOMEM, "mixed families: out of memory");
			break;
		}
		p = end;
	}
	dm_buf_free(&b);
	return rc;
}

// the instantiate image's pages for one split: counts, best-predictor mix and two expansions
typedef struct initacc {
	uint64_t pages, dead, zeros;
	uint64_t mix[DM_NPRED];
	double base_den, sel_den; // bytes at the base family's oracle and at the selector
} initacc;

typedef struct iapass {
	const dm_tree* sel; // the shipped selector, or NULL
	initacc acc[2];     // train, validation; the test split is never read
} iapass;

static int ia_row(void* u, const dm_row* r) {
	iapass* X = u;
	if (r->split == 2) return DM_OK;
	initacc* a = &X->acc[r->split];
	a->pages++;
	if (!r->live) {
		a->dead++;
		a->base_den += 4.0;
		a->sel_den += 4.0;
		return DM_OK;
	}
	uint16_t c[DM_NPRED];
	norm_cost(r, c);
	int arg = -1;
	a->base_den += minc(c, MASK_STD, &arg);
	a->mix[arg]++;
	a->zeros += arg == DM_P_ZERO;
	a->sel_den += X->sel ? c[dm_tree_predict(X->sel, r->feat)] : 0.0;
	return DM_OK;
}

static void put_init(dm_buf* o, const initacc* a, int with_sel) {
	dm_buf_printf(
		o,
		"{\"pages\": %llu, \"dead_pages\": %llu, \"zero_pages\": %llu, "
		"\"raw_bytes\": %llu, \"mix\": {",
		(unsigned long long) a->pages, (unsigned long long) a->dead, (unsigned long long) a->zeros,
		(unsigned long long) a->pages * DM_PAGE
	);
	for (int p = 0; p < DM_NPRED; p++) {
		dm_buf_printf(o, "%s", p ? ", " : "");
		js(o, PRED_NAME[p]);
		dm_buf_printf(o, ": %llu", (unsigned long long) a->mix[p]);
	}
	dm_buf_printf(o, "}, \"base_expansion\": ");
	jnum(o, (double) DM_PAGE * (double) a->pages / a->base_den);
	if (with_sel) {
		dm_buf_printf(o, ", \"selector_expansion\": ");
		jnum(o, (double) DM_PAGE * (double) a->pages / a->sel_den);
	}
	dm_buf_printf(o, "}");
}

// reads the instantiate rows; no selector figure for train, which the selector was fit on
static int emit_instantiate(dm_buf* o, const char* init_dir, const dm_tree* sel, dm_error* err) {
	struct stat st;
	if (stat(init_dir, &st) || !S_ISDIR(st.st_mode)) {
		dm_buf_printf(o, "\"not measured: keep/init-rows is absent\"");
		return DM_OK;
	}
	iapass X;
	memset(&X, 0, sizeof X);
	X.sel = sel;
	visitor v = {&X, ia_row, NULL};
	rdstat io;
	memset(&io, 0, sizeof io);
	int rc = read_rows(init_dir, &v, &io, err);
	if (rc) return rc;
	dm_buf_printf(o, "{\"reads\": ");
	put_reads(o, &io, 0);
	dm_buf_printf(o, ",\n  \"train\": ");
	put_init(o, &X.acc[0], 0);
	dm_buf_printf(o, ",\n  \"validation\": ");
	put_init(o, &X.acc[1], 1);
	dm_buf_printf(o, "}");
	return DM_OK;
}

// #endregion

// #region run and frozen

static const rq LIVE_LADDER[] = {{G_ZSTD_ALL, 0},  {G_ZSTD_LIVE, 0},  {G_EXACT_STD, 0},
								 {G_EXACT_INC, 0}, {G_ORACLE_STD, 0}, {G_ORACLE_INC, 0}};
static const rq TREE_LADDER[] = {{G_SEL_STD, 0}, {G_SEL_INC, 0}, {G_TIER, 0}};

static void an_free(an* A) {
	hm_free(&A->fmap);
	free(A->fam);
	free(A->res);
	cls_free(&A->grp);
	cls_free(&A->dom);
	hm_free(&A->smap);
	free(A->smed);
	free(A->sq);
	free(A->sld);
	free(A->swf);
	for (size_t i = 0; i < A->nwf; i++) free(A->wfn[i]);
	free(A->wfn);
	free(A->spar);
	free(A->schn);
	free(A->sgap);
	hm_free(&A->chmap);
	free(A->chs);
	free(A->ckx);
	memset(A, 0, sizeof *A);
}

static void dirname_of(const char* path, char out[AN_PATH]) {
	snprintf(out, AN_PATH, "%s", path);
	char* slash = strrchr(out, '/');
	if (slash)
		*slash = 0;
	else
		strcpy(out, ".");
}

static int ends_with(const char* s, const char* suffix) {
	size_t n = strlen(s), m = strlen(suffix);
	return n >= m && !strcmp(s + n - m, suffix);
}

// a synthetic run reads keep/synthetic/rows
static int rows_synthetic(const char* rows_dir) {
	char d[AN_PATH];
	snprintf(d, sizeof d, "%s", rows_dir);
	size_t n = strlen(d);
	while (n > 1 && d[n - 1] == '/') d[--n] = 0;
	return ends_with(d, "synthetic/rows");
}

// where the selector files go: beside the output JSON, or for a synthetic run in a synthetic
// directory, so the real selector's files are never overwritten
static int model_dir(const char* out_json, int synthetic, char dir[AN_PATH], dm_error* err) {
	dirname_of(out_json, dir);
	if (!synthetic || ends_with(dir, "/synthetic")) return DM_OK;
	if (strlen(dir) + sizeof "/synthetic" > AN_PATH)
		return dm_err_set(err, DM_EINVAL, "analysis: a path is too long");
	strcat(dir, "/synthetic");
	return dm_mkdir_p(dir, err);
}

// the shipped selector: C and TypeScript bodies plus the tree text that frozen reads back
static int write_model(
	const char* out_json, const dm_tree* t, const int order[], int kstar, int synthetic,
	dm_error* err
) {
	char dir[AN_PATH], path[AN_PATH + 32];
	int rc0 = model_dir(out_json, synthetic, dir, err);
	if (rc0) return rc0;
	dm_buf c = {0}, ts = {0}, tr = {0};
	int rc = dm_tree_emit_c(t, "dm_select_predictor", &c);
	if (!rc) rc = dm_tree_emit_ts(t, "selectPredictor", &ts);
	if (!rc) rc = dm_buf_printf(&tr, "dmselector 1\nk %d\ncatalog", kstar);
	for (int i = 0; !rc && i < kstar; i++) rc = dm_buf_printf(&tr, " %d", order[i]);
	if (!rc) rc = dm_buf_put(&tr, "\n", 1);
	if (!rc) rc = dm_tree_write(t, &tr);
	if (!rc) {
		snprintf(path, sizeof path, "%s/selector.c", dir);
		rc = dm_write_file(path, c.p, c.n, err);
	}
	if (!rc) {
		snprintf(path, sizeof path, "%s/selector.ts", dir);
		rc = dm_write_file(path, ts.p, ts.n, err);
	}
	if (!rc) {
		snprintf(path, sizeof path, "%s/selector.tree", dir);
		rc = dm_write_file(path, tr.p, tr.n, err);
	}
	dm_buf_free(&c);
	dm_buf_free(&ts);
	dm_buf_free(&tr);
	return rc;
}

static void put_reads(dm_buf* o, const rdstat* io, uint64_t stats_bad) {
	dm_buf_printf(
		o,
		"{\"files\": %llu, \"rows\": %llu, \"bad_rows\": %llu, \"short_files\": %llu, "
		"\"partial_tail_bytes\": %llu, \"stats_lines_bad\": %llu, \"stale_schema_files\": %llu}",
		(unsigned long long) io->files, (unsigned long long) io->rows,
		(unsigned long long) io->bad_rows, (unsigned long long) io->short_files,
		(unsigned long long) io->partial_bytes, (unsigned long long) stats_bad,
		(unsigned long long) io->stale_files
	);
}

static void put_pareto(dm_buf* o, const p2* P, int have_stats) {
	if (!P->snaps_ok) {
		dm_buf_printf(
			o,
			"\"not measured: %llu snapshots had no decode stats; "
			"keep/snap_stats.jsonl %s\"",
			(unsigned long long) P->snaps_missing,
			have_stats ? "had no usable line for them" : "is absent"
		);
		return;
	}
	dm_buf_put(o, "[", 1);
	for (int k = 0; k < AN_CAT_MAX; k++) {
		int front = 1;
		for (int j = 0; j < AN_CAT_MAX; j++) {
			if (j == k) continue;
			int le = P->pbytes[j] <= P->pbytes[k] && P->pns[j] <= P->pns[k];
			int lt = P->pbytes[j] < P->pbytes[k] || P->pns[j] < P->pns[k];
			if (le && lt) front = 0;
		}
		dm_buf_printf(o, "%s\n   {\"k\": %d, \"bytes\": ", k ? "," : "", k + 1);
		jnum(o, P->pbytes[k]);
		dm_buf_put(o, ", \"decode_ns\": ", 15);
		jnum(o, P->pns[k]);
		dm_buf_printf(o, ", \"pages\": %llu, \"ns_per_page\": ", (unsigned long long) P->ppages[k]);
		jnum(o, P->pns[k] / (double) P->ppages[k]);
		dm_buf_printf(o, ", \"frontier\": %s}", front ? "true" : "false");
	}
	dm_buf_put(o, "]", 1);
}

// the page-hash checkpoint against the derived incremental cost: chain totals with each root stored
// whole, then the increments alone (children only) in their own block
static int put_checkpoints(dm_buf* o, an* A) {
	size_t nc = A->chmap.n;
	if (!nc) {
		dm_buf_printf(o, "\"not measured: no snapshot in keep/snap_stats.jsonl has a chain\"");
		return DM_OK;
	}
	double *pr = malloc(nc * sizeof *pr), *dr = malloc(nc * sizeof *dr);
	if (!pr || !dr) {
		free(pr);
		free(dr);
		return DM_ENOMEM;
	}
	double ph = 0, dv = 0, raw = 0;
	for (size_t c = 0; c < nc; c++) {
		const double* ch = A->chs + 3 * c;
		ph += ch[0];
		dv += ch[1];
		raw += ch[2];
		pr[c] = ch[2] / ch[0];
		dr[c] = ch[2] / ch[1];
	}
	const double* inc = A->ck_inc;
	dm_buf_printf(
		o,
		"{\"snapshots\": %llu, \"roots\": %llu, \"chains\": %zu, "
		"\"snapshots_without_chain\": %llu, \"pages\": %.0f, \"raw_bytes\": ",
		(unsigned long long) (A->nckx + A->ck_roots), (unsigned long long) A->ck_roots, nc,
		(unsigned long long) A->ck_unplaced, raw / DM_PAGE
	);
	jnum(o, raw);
	dm_buf_printf(o, ", \"pagehash_bytes\": ");
	jnum(o, ph);
	dm_buf_printf(o, ", \"derived_bytes\": ");
	jnum(o, dv);
	dm_buf_printf(o, ", \"pagehash_expansion\": ");
	jnum(o, raw / ph);
	dm_buf_printf(o, ", \"derived_expansion\": ");
	jnum(o, raw / dv);
	dm_buf_printf(o, ", \"chain_median_pagehash_expansion\": ");
	jnum(o, median_of(pr, nc));
	dm_buf_printf(o, ", \"chain_median_derived_expansion\": ");
	jnum(o, median_of(dr, nc));
	dm_buf_printf(o, ", \"increments_only\": {\"snapshots\": %zu, \"raw_bytes\": ", A->nckx);
	jnum(o, inc[2]);
	dm_buf_printf(o, ", \"pagehash_bytes\": ");
	jnum(o, inc[0]);
	dm_buf_printf(o, ", \"derived_bytes\": ");
	jnum(o, inc[1]);
	dm_buf_printf(o, ", \"pagehash_expansion\": ");
	jnum(o, inc[2] / inc[0]);
	dm_buf_printf(o, ", \"derived_expansion\": ");
	jnum(o, inc[2] / inc[1]);
	dm_buf_printf(o, ", \"snapshot_median_derived_expansion\": ");
	jnum(o, median_of(A->ckx, A->nckx));
	dm_buf_printf(o, "}}");
	free(pr);
	free(dr);
	return DM_OK;
}

static const char SAVINGS_WHAT[] =
	"validation split (split 1), live rows; a fraction of the incremental "
	"oracle's savings over raw, dead pages excluded";

// what each aggregation of a figure means; value, lo and hi are the byte-weighted one
static void put_aggregation(dm_buf* o) {
	dm_buf_printf(
		o, "{\"value\": \"byte: ratio of sums, raw bytes over cost bytes of the units\", "
		   "\"snapshot\": \"mean over snapshots of each snapshot's raw over cost\", "
		   "\"family\": \"mean over families of each family's ratio of sums\", "
		   "\"domain\": \"mean over domains of each domain's ratio of sums; mixed families have no "
		   "domain\", "
		   "\"worst_decile\": \"mean of the worst tenth of the family ratios\", "
		   "\"interval\": \"95 percent percentile bootstrap over families; the domain aggregate "
		   "resamples "
		   "families inside each domain\"}"
	);
}

// the directory part the exports name: a synthetic run's files sit in a synthetic directory
static const char* model_prefix(const char* out_json, int synthetic) {
	char dir[AN_PATH];
	dirname_of(out_json, dir);
	return synthetic && !ends_with(dir, "/synthetic") ? "synthetic/" : "";
}

// one headline object: rows, binary families, the M3 ladder and the catalog savings of one view;
// the adapter view adds the same ladder over workload families
static int put_headline(dm_buf* o, an* A, int view, const char* what, int seed, dm_error* err) {
	rq fl[AN_CAT_MAX];
	for (int k = 0; k < AN_CAT_MAX; k++) fl[k] = (rq){G_CAT_ORACLE + k, 1};
	dm_buf_printf(o, "{");
	put_pop(o, A, "population", what);
	dm_buf_printf(
		o, ", \"rows\": %llu, \"families\": %zu, \"family_unit\": \"binary family\", \"m3\": ",
		(unsigned long long) A->vrows[view], count_families(A, view)
	);
	int rc = emit_block(o, A, view, LIVE_LADDER, 6, -1, (uint64_t) seed, err);
	if (rc) return rc;
	if (view == AN_V_ADAPT) {
		dm_buf_printf(
			o, ",\n  \"workload_families\": %zu, \"m3_by_workload_family\": ",
			count_families(A, AN_V_WFAM)
		);
		if ((rc = emit_block(o, A, AN_V_WFAM, LIVE_LADDER, 6, -1, (uint64_t) seed + 2, err)))
			return rc;
	}
	dm_buf_printf(o, ",\n  \"catalog_savings\": ");
	if ((rc = emit_block(o, A, view, fl, AN_CAT_MAX, 1, (uint64_t) seed + 1, err))) return rc;
	dm_buf_printf(o, ",\n  ");
	put_pop(o, A, "catalog_savings_population", SAVINGS_WHAT);
	dm_buf_printf(o, "}");
	return DM_OK;
}

static int path_too_long(const char* p) {
	return strlen(p) > AN_PATH / 2;
}

int dm_analysis_run(const char* rows_dir, const char* out_json, dm_error* err) {
	if (path_too_long(rows_dir) || path_too_long(out_json))
		return dm_err_set(err, DM_EINVAL, "analysis: a path is too long");
	an A;
	memset(&A, 0, sizeof A);
	A.capres = AN_RESERVOIR;
	A.rng = 0x5eedull;
	int synthetic = rows_synthetic(rows_dir);
	A.pop = synthetic ? POP_SYN : POP_REAL;
	model M;
	memset(&M, 0, sizeof M);
	dm_tree *lc = NULL, *sh = NULL;
	uint32_t *lc_size = NULL, *ids = NULL, *perm = NULL;
	uint32_t* ridx = NULL;
	uint8_t* sel = NULL;
	double *lc_sum = NULL, *sh_sum = NULL, *sh_orc = NULL;
	uint64_t* sh_n = NULL;
	int* sh_ok = NULL;
	hmap fl = {0};
	int order[AN_CAT_MAX];
	size_t nlc = 0, caplc = 0, F = 0, ng = 0;
	char path[AN_PATH];
	dm_buf o = {0};
	int rc = DM_OK;

	A.res = malloc(A.capres * sizeof *A.res);
	if (!A.res) {
		rc = dm_err_set(err, DM_ENOMEM, "reservoir: out of memory");
		goto out;
	}
	snprintf(path, sizeof path, "%s/../snap_stats.jsonl", rows_dir);
	load_stats(&A, path);
	snprintf(path, sizeof path, "%s/../groups.tsv", rows_dir);
	load_classes(&A.grp, path);
	snprintf(path, sizeof path, "%s/../domains.tsv", rows_dir);
	load_classes(&A.dom, path);
	visitor v1 = {&A, p1_row, p1_end};
	if ((rc = read_rows(rows_dir, &v1, &A.io, err))) goto out;
	if (A.oom) {
		rc = dm_err_set(err, DM_ENOMEM, "analysis: out of memory");
		goto out;
	}
	if (!A.nres) {
		rc = dm_err_set(err, DM_EINVAL, "no live training rows in %s", rows_dir);
		goto out;
	}
	greedy_order(&A, order);

	// the reservoir's families, numbered, for the learning curve
	ridx = malloc(A.nres * sizeof *ridx);
	ids = malloc(A.nres * sizeof *ids);
	if (!ridx || !ids) {
		rc = dm_err_set(err, DM_ENOMEM, "out of memory");
		goto out;
	}
	for (size_t i = 0; i < A.nres; i++) {
		int fresh = 0;
		long ix = hm_get(&fl, A.res[i].family, 1, &fresh);
		if (ix < 0) {
			rc = dm_err_set(err, DM_ENOMEM, "out of memory");
			goto out;
		}
		F += fresh;
		ridx[i] = (uint32_t) ix;
	}

	// trees: standalone, incremental, and one per catalog size
	if ((rc = dm_tree_train(
			 A.res, A.nres, NULL, A.nres, MASK_STD, AN_MAX_DEPTH, AN_MIN_LEAF, &M.std, err
		 )))
		goto out;
	if ((rc = dm_tree_train(
			 A.res, A.nres, NULL, A.nres, MASK_ALL, AN_MAX_DEPTH, AN_MIN_LEAF, &M.inc, err
		 )))
		goto out;
	for (int k = 0; k < AN_CAT_MAX; k++) {
		M.mask[k] = catalog_mask(order, k + 1);
		M.have[k] = 1;
		if ((rc = dm_tree_train(
				 A.res, A.nres, NULL, A.nres, M.mask[k], AN_MAX_DEPTH, AN_MIN_LEAF, &M.cat[k], err
			 )))
			goto out;
	}

	// learning curve: random subsets of the families, doubling in size, AN_LC_REPS each
	perm = malloc((F ? F : 1) * sizeof *perm);
	sel = malloc(F ? F : 1);
	if (!perm || !sel) {
		rc = dm_err_set(err, DM_ENOMEM, "out of memory");
		goto out;
	}
	for (size_t i = 0; i < F; i++) perm[i] = (uint32_t) i;
	for (size_t n = 1; n < F; n *= 2) {
		for (int rep = 0; rep < AN_LC_REPS; rep++) {
			for (size_t i = F; i > 1; i--) {
				size_t j = rnd(&A.rng) % i;
				uint32_t t = perm[i - 1];
				perm[i - 1] = perm[j];
				perm[j] = t;
			}
			memset(sel, 0, F);
			for (size_t i = 0; i < n; i++) sel[perm[i]] = 1;
			size_t m = 0;
			for (size_t i = 0; i < A.nres; i++)
				if (sel[ridx[i]]) ids[m++] = (uint32_t) i;
			if (nlc == caplc) {
				size_t nc = caplc ? caplc * 2 : 16;
				dm_tree* nt = realloc(lc, nc * sizeof *nt);
				uint32_t* ns = realloc(lc_size, nc * sizeof *ns);
				if (!nt || !ns) {
					free(nt);
					free(ns);
					rc = dm_err_set(err, DM_ENOMEM, "out of memory");
					goto out;
				}
				lc = nt;
				lc_size = ns;
				caplc = nc;
			}
			if ((rc = dm_tree_train(
					 A.res, A.nres, ids, m, MASK_STD, AN_MAX_DEPTH, AN_MIN_LEAF, &lc[nlc], err
				 )))
				goto out;
			lc_size[nlc++] = (uint32_t) n;
		}
	}

	// shift: one tree per toolchain group, priced on every other group
	ng = A.grp.n;
	size_t gn = ng ? ng : 1;
	sh = calloc(gn, sizeof *sh);
	sh_ok = calloc(gn, sizeof *sh_ok);
	sh_sum = calloc(gn, sizeof *sh_sum);
	sh_orc = calloc(gn, sizeof *sh_orc);
	sh_n = calloc(gn, sizeof *sh_n);
	lc_sum = calloc(nlc ? nlc : 1, sizeof *lc_sum);
	if (!sh || !sh_ok || !sh_sum || !sh_orc || !sh_n || !lc_sum) {
		rc = dm_err_set(err, DM_ENOMEM, "out of memory");
		goto out;
	}
	for (size_t g = 0; g < ng; g++) {
		size_t m = 0;
		for (size_t i = 0; i < A.nres; i++)
			if (cls_of(&A.grp, A.res[i].family) == (int) g) ids[m++] = (uint32_t) i;
		if (!m) continue;
		if ((rc = dm_tree_train(
				 A.res, A.nres, ids, m, MASK_STD, AN_MAX_DEPTH, AN_MIN_LEAF, &sh[g], err
			 )))
			goto out;
		sh_ok[g] = 1;
	}

	// validation pass: every tree and every catalog size on the validation split
	p2 P;
	memset(&P, 0, sizeof P);
	P.A = &A;
	P.M = &M;
	P.nlc = nlc;
	P.lc = lc;
	P.lc_sum = lc_sum;
	P.ng = ng;
	P.sh_ok = sh_ok;
	P.sh = sh;
	P.sh_sum = sh_sum;
	P.sh_orc = sh_orc;
	P.sh_n = sh_n;
	visitor v2 = {&P, p2_row, p2_end};
	rdstat io2;
	memset(&io2, 0, sizeof io2);
	if ((rc = read_rows(rows_dir, &v2, &io2, err))) goto out;
	if (A.oom) {
		rc = dm_err_set(err, DM_ENOMEM, "analysis: out of memory");
		goto out;
	}

	// the shipped catalog: the smallest K that keeps 90% of the oracle's savings, else every K
	int k90 = 0;
	for (int k = 0; k < AN_CAT_MAX && !k90; k++) {
		rq q = {G_CAT_ORACLE + k, 1};
		if (point_of(&A, &q, AN_V_ALL, 1) >= 0.90) k90 = k + 1;
	}
	int kstar = k90 ? k90 : AN_CAT_MAX;

	double std_r = 0, std_o = 0, inc_r = 0, inc_o = 0, stg = 0, inc_fb = 0;
	size_t n0 = 0, n1 = 0;
	for (size_t i = 0; i < A.nfam; i++) {
		const fam* f = &A.fam[i];
		if (f->view != AN_V_ALL) continue;
		if (f->split == 0) n0++;
		if (f->split != 1) continue;
		n1++;
		std_r += f->s[G_SEL_STD];
		std_o += f->s[G_ORACLE_STD];
		inc_r += f->s[G_SEL_INC];
		inc_o += f->s[G_ORACLE_INC];
		stg += f->s[G_STAGED];
		inc_fb += f->s[G_SEL_INC_FB];
	}

	rq fl2[AN_CAT_MAX];
	for (int k = 0; k < AN_CAT_MAX; k++) fl2[k] = (rq){G_CAT_ORACLE + k, 1};

	dm_buf_printf(&o, "{\n \"schema\": 1,\n \"population\": ");
	js(&o, synthetic ? "synthetic" : A.pop);
	dm_buf_printf(&o, ",\n \"aggregation\": ");
	put_aggregation(&o);
	dm_buf_printf(&o, ",\n \"reads\": ");
	put_reads(&o, &A.io, A.stats_bad);
	dm_buf_printf(
		&o,
		",\n \"test_rows_skipped\": %llu,\n \"families\": {\"train\": %zu, \"validation\": %zu, ",
		(unsigned long long) A.test_rows, n0, n1
	);
	put_pop(
		&o, &A, "population",
		"(family, split) pairs of the all view, binary families, adapter families included"
	);
	dm_buf_printf(&o, "},\n");
	dm_buf_printf(
		&o,
		" \"reservoir\": {\"capacity\": %zu, \"live_train_rows\": %llu, \"kept\": %zu, "
		"\"families\": %zu, ",
		(size_t) AN_RESERVOIR, (unsigned long long) A.seen, A.nres, F
	);
	put_pop(&o, &A, "population", "live rows of the train split (split 0), adapter rows included");
	dm_buf_printf(&o, "},\n");
	dm_buf_printf(&o, " \"validation_live_rows\": %llu,\n", (unsigned long long) P.live_rows);
	dm_buf_printf(&o, " \"m8\": ");
	put_m8(&o, A.m8[AN_V_ALL], &A);
	dm_buf_printf(&o, ",\n \"m8_by_fuel_gap\": [");
	for (int g = 0, first = 1; g < AN_NGAP; g++) {
		uint64_t pages = 0;
		for (int b = 0; b < AN_NCHG; b++) pages += A.m8gap[g][b];
		if (!pages) continue;
		dm_buf_printf(&o, "%s{\"fuel_gap_log2\": %d, \"m8\": ", first ? "" : ", ", g + 20);
		put_m8(&o, A.m8gap[g], NULL);
		dm_buf_printf(&o, "}");
		first = 0;
	}
	dm_buf_printf(&o, "],\n ");
	put_pop(
		&o, &A, "m8_by_fuel_gap_population",
		"pages with a parent on the fuel ladder (ladder 0), by the fuel gap to the parent"
	);
	dm_buf_printf(&o, ",\n");

	dm_buf_printf(&o, " ");
	put_pop(
		&o, &A, "ladder_population",
		"byte-weighted over binary families; train is split 0, validation split 1, overall both"
	);
	dm_buf_printf(&o, ",\n \"ladder\": {\n  \"train\": ");
	if ((rc = emit_block(&o, &A, AN_V_ALL, LIVE_LADDER, 6, 0, 1, err))) goto out;
	rq vl[9];
	memcpy(vl, LIVE_LADDER, sizeof LIVE_LADDER);
	memcpy(vl + 6, TREE_LADDER, sizeof TREE_LADDER);
	dm_buf_printf(&o, ",\n  \"validation\": ");
	if ((rc = emit_block(&o, &A, AN_V_ALL, vl, 9, 1, 2, err))) goto out;
	dm_buf_printf(&o, ",\n  \"overall\": ");
	if ((rc = emit_block(&o, &A, AN_V_ALL, LIVE_LADDER, 6, -1, 3, err))) goto out;
	dm_buf_printf(&o, "\n },\n");

	dm_buf_printf(&o, " \"catalog\": {\"order\": [");
	for (int k = 0; k < AN_CAT_MAX; k++) {
		dm_buf_printf(&o, "%s", k ? ", " : "");
		js(&o, PRED_NAME[order[k]]);
	}
	dm_buf_printf(&o, "],\n  \"savings\": ");
	if ((rc = emit_block(&o, &A, AN_V_ALL, fl2, AN_CAT_MAX, 1, 4, err))) goto out;
	dm_buf_printf(&o, ",\n  ");
	put_pop(&o, &A, "savings_population", SAVINGS_WHAT);
	dm_buf_printf(&o, ",\n  \"d1_k90\": %d,\n  \"exported_k\": %d\n },\n", k90, kstar);

	rq cs = {G_CAT_SEL + kstar - 1, 0};
	dm_buf_printf(&o, " \"catalog_selector\": ");
	if ((rc = emit_block(&o, &A, AN_V_ALL, &cs, 1, 1, 5, err))) goto out;
	dm_buf_printf(&o, ",\n ");
	put_pop(&o, &A, "catalog_selector_population", "validation split (split 1), live rows");
	dm_buf_printf(&o, ",\n");

	dm_buf_printf(&o, " \"selector\": {");
	put_pop(
		&o, &A, "population",
		"validation split (split 1), live rows; every ratio is selector "
		"bytes over oracle bytes on the validation families"
	);
	dm_buf_printf(
		&o,
		", \"standalone_nodes\": %zu, \"incremental_nodes\": %zu, "
		"\"exported_nodes\": %zu, \"validation_over_oracle_standalone\": ",
		M.std.n, M.inc.n, M.cat[kstar - 1].n
	);
	jnum(&o, std_r / std_o);
	dm_buf_printf(&o, ", \"validation_over_oracle_incremental\": ");
	jnum(&o, inc_r / inc_o);
	// both ratios are selector bytes over oracle bytes on the validation families
	dm_buf_printf(&o, ", \"validation_over_oracle_incremental_fallback\": ");
	jnum(&o, inc_fb / inc_o);
	dm_buf_printf(&o, ", \"validation_over_oracle_staged\": ");
	jnum(&o, stg / inc_o);
	dm_buf_printf(&o, "},\n");

	dm_buf_printf(&o, " \"learning_curve\": [");
	int first = 1;
	for (size_t t = 0; t < nlc;) {
		size_t e = t;
		double sum = 0;
		while (e < nlc && lc_size[e] == lc_size[t]) sum += lc_sum[e++] / P.oracle_sum;
		dm_buf_printf(
			&o, "%s{\"families\": %u, \"reps\": %zu, \"cost_over_oracle\": ", first ? "" : ", ",
			lc_size[t], e - t
		);
		jnum(&o, sum / (double) (e - t));
		dm_buf_put(&o, "}", 1);
		first = 0;
		t = e;
	}
	dm_buf_printf(
		&o, "%s{\"families\": %zu, \"reps\": 1, \"cost_over_oracle\": ", first ? "" : ", ", F
	);
	jnum(&o, std_r / std_o);
	dm_buf_printf(&o, "}],\n ");
	put_pop(
		&o, &A, "learning_curve_population",
		"random subsets of the reservoir's families, scored on "
		"validation split (split 1) live rows"
	);
	dm_buf_printf(&o, ",\n \"shift\": ");
	if (!ng) {
		dm_buf_printf(&o, "\"not measured: keep/groups.tsv is absent\"");
	}
	else {
		dm_buf_put(&o, "[", 1);
		int any = 0;
		for (size_t g = 0; g < ng; g++) {
			if (!sh_ok[g] || !sh_n[g]) continue;
			dm_buf_printf(&o, "%s{\"train_group\": ", any ? ", " : "");
			js(&o, A.grp.name[g]);
			dm_buf_printf(
				&o,
				", \"validation_rows\": %llu, \"cost_over_oracle\": ", (unsigned long long) sh_n[g]
			);
			jnum(&o, sh_sum[g] / sh_orc[g]);
			dm_buf_put(&o, "}", 1);
			any = 1;
		}
		dm_buf_put(&o, "]", 1);
	}
	dm_buf_printf(&o, ",\n ");
	put_pop(
		&o, &A, "shift_population",
		"validation split (split 1) live rows of the families outside "
		"the tree's toolchain group"
	);
	dm_buf_printf(&o, ",\n \"pareto\": ");
	put_pareto(&o, &P, A.have_stats);
	dm_buf_printf(&o, ",\n ");
	put_pop(
		&o, &A, "pareto_population",
		"validation split (split 1) live rows of snapshots with a stats "
		"line; page-weighted decode ns"
	);
	dm_buf_printf(&o, ",\n \"checkpoints\": ");
	if ((rc = put_checkpoints(&o, &A))) goto out;
	dm_buf_printf(&o, ",\n ");
	put_pop(
		&o, &A, "checkpoints_population",
		"snapshots with a chain in keep/snap_stats.jsonl; a child "
		"counts only the pages that have a parent"
	);

	// the headline figures over q >= 3, by population, and the figures at each q level
	dm_buf_printf(&o, ",\n \"headline_q3_corpus\": ");
	if ((rc = put_headline(&o, &A, AN_V_HI, "corpus snapshots (ladders 0-3) with q >= 3", 20, err)))
		goto out;
	dm_buf_printf(&o, ",\n \"headline_q4_adapters\": ");
	if ((rc = put_headline(
			 &o, &A, AN_V_ADAPT,
			 "adapter snapshots (ladder 5) with q >= 3; adapters "
			 "reach q 4 or q 2 only",
			 22, err
		 )))
		goto out;
	dm_buf_printf(&o, ",\n \"headline_q3plus_combined\": ");
	if ((rc = put_headline(
			 &o, &A, AN_V_COMB,
			 "corpus snapshots with q >= 3 and adapter snapshots with "
			 "q >= 3, pooled by bytes",
			 25, err
		 )))
		goto out;
	dm_buf_printf(&o, ",\n \"q_levels\": [");
	for (int i = 0; i <= AN_Q_MAX + 1; i++) {
		int view = i <= AN_Q_MAX ? AN_V_Q + i : AN_V_QU;
		dm_buf_printf(&o, "%s\n  {\"q\": ", i ? "," : "");
		if (i <= AN_Q_MAX)
			dm_buf_printf(&o, "%d", i);
		else
			js(&o, "unknown");
		dm_buf_printf(
			&o, ", \"rows\": %llu, \"adapter_rows\": %llu, \"families\": %zu, \"m3\": ",
			(unsigned long long) A.vrows[view], (unsigned long long) A.arows[view],
			count_families(&A, view)
		);
		if ((rc = emit_block(&o, &A, view, LIVE_LADDER, 6, -1, 27 + view, err))) goto out;
		dm_buf_printf(&o, ", \"m8\": ");
		put_m8(&o, A.m8[view], NULL);
		dm_buf_printf(&o, "}");
	}
	dm_buf_printf(&o, "],\n ");
	put_pop(
		&o, &A, "q_levels_population",
		"corpus and adapter snapshots at each q; an adapter snapshot "
		"carries its run's q, and adapter_rows counts them inside rows; families are binary "
		"families"
	);
	dm_buf_printf(&o, ",\n");

	dm_buf_printf(&o, " \"instantiate\": ");
	snprintf(path, sizeof path, "%s/../init-rows", rows_dir);
	if ((rc = emit_instantiate(&o, path, M.cat[kstar - 1].n ? &M.cat[kstar - 1] : NULL, err)))
		goto out;
	dm_buf_printf(&o, ",\n ");
	dm_buf_printf(
		&o, "\"instantiate_population\": \"keep/init-rows (the instantiate images), train and "
			"validation splits, test split excluded\""
	);
	const char* xp = model_prefix(out_json, synthetic);
	dm_buf_printf(
		&o,
		",\n \"exports\": {\"c\": \"%sselector.c\", \"ts\": \"%sselector.ts\", "
		"\"tree\": \"%sselector.tree\"}\n}\n",
		xp, xp, xp
	);

	if ((rc = write_model(out_json, &M.cat[kstar - 1], order, kstar, synthetic, err))) goto out;
	rc = dm_write_file(out_json, o.p, o.n, err);

out:
	dm_buf_free(&o);
	hm_free(&fl);
	dm_tree_free(&M.std);
	dm_tree_free(&M.inc);
	for (int k = 0; k < AN_CAT_MAX; k++) dm_tree_free(&M.cat[k]);
	for (size_t t = 0; t < nlc; t++) dm_tree_free(&lc[t]);
	for (size_t g = 0; g < ng; g++) dm_tree_free(&sh[g]);
	free(lc);
	free(lc_size);
	free(sh);
	free(sh_ok);
	free(sh_sum);
	free(sh_orc);
	free(sh_n);
	free(lc_sum);
	free(ridx);
	free(ids);
	free(perm);
	free(sel);
	an_free(&A);
	return rc;
}

int dm_analysis_frozen(
	const char* rows_dir, const char* tree_path, const char* out_json, dm_error* err
) {
	if (path_too_long(rows_dir) || path_too_long(tree_path) || path_too_long(out_json))
		return dm_err_set(err, DM_EINVAL, "frozen: a path is too long");
	char path[AN_PATH];
	snprintf(path, sizeof path, "%s/../../ctl/frozen-ok", rows_dir);
	if (access(path, F_OK)) return dm_err_set(err, DM_EREFUSE, "frozen: %s is missing", path);
	struct stat st;
	if (stat(out_json, &st) == 0)
		return dm_err_set(
			err, DM_EREFUSE, "frozen: %s exists; the test split is priced once", out_json
		);

	dm_buf tb = {0}, o = {0};
	hmap mx = {0}, mseen = {0};
	dm_tree tree;
	memset(&tree, 0, sizeof tree);
	an A;
	memset(&A, 0, sizeof A);
	model M;
	memset(&M, 0, sizeof M);
	int rc = dm_read_file(tree_path, &tb, 1u << 20, err);
	if (rc) goto out;
	const char* p = (const char*) tb.p;
	int K = 0, used = 0;
	if (sscanf(p, "dmselector 1\nk %d\ncatalog%n", &K, &used) != 1 || K < 1 || K > AN_CAT_MAX) {
		rc = dm_err_set(err, DM_EINVAL, "frozen: %s is not a selector file", tree_path);
		goto out;
	}
	p += used;
	uint32_t mask = BIT(DM_P_RAW);
	for (int i = 0; i < K; i++) {
		int id = 0, u = 0;
		if (sscanf(p, "%d%n", &id, &u) != 1 || id < 0 || id >= AN_CAT_MAX) {
			rc = dm_err_set(err, DM_EINVAL, "frozen: bad catalog in %s", tree_path);
			goto out;
		}
		mask |= BIT(id);
		p += u;
	}
	if (*p++ != '\n') {
		rc = dm_err_set(err, DM_EINVAL, "frozen: bad catalog line in %s", tree_path);
		goto out;
	}
	if ((rc = dm_tree_read(p, &tree, &p, err))) goto out;
	M.have[K - 1] = 1;
	M.mask[K - 1] = mask;
	M.cat[K - 1] = tree;

	snprintf(path, sizeof path, "%s/../mixed_families.txt", rows_dir);
	if ((rc = load_mixed(path, &mx, err))) goto out;
	ftx X = {.A = &A, .M = &M, .mx = &mx, .mseen = &mseen};
	visitor v = {&X, ft_row, ft_end};
	if ((rc = read_rows(rows_dir, &v, &A.io, err))) goto out;
	if (A.oom) {
		rc = dm_err_set(err, DM_ENOMEM, "frozen: out of memory");
		goto out;
	}

	rq sel = {G_CAT_SEL + K - 1, 0}, sav = {G_CAT_ORACLE + K - 1, 1};
	size_t n2 = 0;
	for (size_t i = 0; i < A.nfam; i++) n2 += A.fam[i].view == AN_V_ALL && A.fam[i].split == 2;
	dm_buf_printf(
		&o, "{\n \"schema\": 1,\n \"split\": \"test\",\n "
			"\"population\": \"test split (split 2), live rows of corpus runs (ladders 0-3) and "
			"adapter runs "
			"(ladder 5), mixed families and the validation group excluded; byte-weighted over "
			"binary families\","
			"\n \"aggregation\": "
	);
	put_aggregation(&o);
	dm_buf_printf(&o, ",\n \"reads\": ");
	put_reads(&o, &A.io, A.stats_bad);
	dm_buf_printf(&o, ",\n \"k\": %d,\n \"tree\": ", K);
	js(&o, tree_path);
	dm_buf_printf(
		&o,
		",\n \"families\": %zu,\n \"mixed_families\": {\"listed\": %zu, "
		"\"excluded\": %zu, \"rows_excluded\": %llu},\n \"ladder\": ",
		n2, mx.n, mseen.n, (unsigned long long) X.mrows
	);
	if ((rc = emit_block(&o, &A, AN_V_ALL, LIVE_LADDER, 6, 2, 1, err))) goto out;
	dm_buf_printf(&o, ",\n \"catalog_savings\": ");
	if ((rc = emit_block(&o, &A, AN_V_ALL, &sav, 1, 2, 2, err))) goto out;
	dm_buf_printf(&o, ",\n \"catalog_selector\": ");
	if ((rc = emit_block(&o, &A, AN_V_ALL, &sel, 1, 2, 3, err))) goto out;
	dm_buf_printf(&o, "\n}\n");
	rc = dm_write_file(out_json, o.p, o.n, err);

out:
	dm_tree_free(&tree);
	dm_buf_free(&tb);
	dm_buf_free(&o);
	hm_free(&mx);
	hm_free(&mseen);
	an_free(&A);
	return rc;
}

// #endregion
