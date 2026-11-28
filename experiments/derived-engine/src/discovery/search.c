#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "dsl.h"
#include "log.h"
#include "pools.h"
#include "util.h"

#define WEAK __attribute__((weak))

// #region gpu stand-ins and clock

WEAK int dm_gpu_init(uint64_t mem_cap, dm_error* err) {
	(void) mem_cap;
	return dm_err_set(err, DM_ENOTSUP, "built without CUDA");
}

WEAK int dm_gpu_load(int slot, const dm_sample* samples, size_t ns, dm_error* err) {
	(void) slot, (void) samples, (void) ns;
	return dm_err_set(err, DM_ENOTSUP, "built without CUDA");
}

WEAK int dm_gpu_screen(int slot, const dm_dsl* progs, size_t np, uint32_t* bits, dm_error* err) {
	(void) slot, (void) progs, (void) np, (void) bits;
	return dm_err_set(err, DM_ENOTSUP, "built without CUDA");
}

WEAK int dm_gpu_info_get(dm_gpu_info* gi) {
	(void) gi;
	return DM_ENOTSUP;
}

WEAK void dm_gpu_shutdown(void) {
}

static double now_s(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double) ts.tv_sec + (double) ts.tv_nsec * 1e-9;
}

// #endregion

// #region sets and gain

typedef struct u64set {
	uint64_t* k;
	size_t cap, n;
} u64set;

// 1 when added, 0 when already there, -1 on out of memory; key 0 is stored as 1
static int u64set_add(u64set* s, uint64_t key) {
	if (!key) key = 1;
	if ((s->n + 1) * 2 > s->cap) {
		size_t nc = s->cap ? s->cap * 2 : 1 << 12;
		uint64_t* nk = calloc(nc, sizeof *nk);
		if (!nk) return -1;
		for (size_t i = 0; i < s->cap; i++) {
			if (!s->k[i]) continue;
			size_t j = (size_t) ((s->k[i] * 0x9E3779B97F4A7C15ull) >> 20) & (nc - 1);
			while (nk[j]) j = (j + 1) & (nc - 1);
			nk[j] = s->k[i];
		}
		free(s->k);
		s->k = nk;
		s->cap = nc;
	}
	size_t j = (size_t) ((key * 0x9E3779B97F4A7C15ull) >> 20) & (s->cap - 1);
	while (s->k[j]) {
		if (s->k[j] == key) return 0;
		j = (j + 1) & (s->cap - 1);
	}
	s->k[j] = key;
	s->n++;
	return 1;
}

// fingerprint set that remembers the smallest program seen for each key
typedef struct fpmap {
	uint64_t *k, *v;
	size_t cap, n;
} fpmap;

static void fpmap_free(fpmap* m) {
	free(m->k);
	free(m->v);
	memset(m, 0, sizeof *m);
}

// 1 when the key is new or val is smaller than the stored one, 0 when not, -1 on out of memory
static int fpmap_admit(fpmap* m, uint64_t key, uint64_t val) {
	if (!key) key = 1;
	if ((m->n + 1) * 2 > m->cap) {
		size_t nc = m->cap ? m->cap * 2 : 1 << 12;
		uint64_t *nk = calloc(nc, sizeof *nk), *nv = calloc(nc, sizeof *nv);
		if (!nk || !nv) {
			free(nk);
			free(nv);
			return -1;
		}
		for (size_t i = 0; i < m->cap; i++) {
			if (!m->k[i]) continue;
			size_t j = (size_t) ((m->k[i] * 0x9E3779B97F4A7C15ull) >> 20) & (nc - 1);
			while (nk[j]) j = (j + 1) & (nc - 1);
			nk[j] = m->k[i];
			nv[j] = m->v[i];
		}
		free(m->k);
		free(m->v);
		m->k = nk;
		m->v = nv;
		m->cap = nc;
	}
	size_t j = (size_t) ((key * 0x9E3779B97F4A7C15ull) >> 20) & (m->cap - 1);
	while (m->k[j]) {
		if (m->k[j] == key) {
			if (val >= m->v[j]) return 0;
			m->v[j] = val;
			return 1;
		}
		j = (j + 1) & (m->cap - 1);
	}
	m->k[j] = key;
	m->v[j] = val;
	m->n++;
	return 1;
}

static int u64set_has(const u64set* s, uint64_t key) {
	if (!key) key = 1;
	if (!s->cap) return 0;
	size_t j = (size_t) ((key * 0x9E3779B97F4A7C15ull) >> 20) & (s->cap - 1);
	while (s->k[j]) {
		if (s->k[j] == key) return 1;
		j = (j + 1) & (s->cap - 1);
	}
	return 0;
}

static void gain_fast(
	const uint32_t* bits, const dm_sample* samples, size_t ns, int64_t* saved, uint32_t* wins
) {
	int64_t sv = 0;
	uint32_t w = 0;
	for (size_t i = 0; i < ns; i++) {
		if (bits[i] == UINT32_MAX) continue;
		int cost = dm_dsl_bytes(bits[i]);
		if (cost < (int) samples[i].best_cost) {
			sv += (int) samples[i].best_cost - cost;
			w++;
		}
	}
	*saved = sv;
	*wins = w;
}

static int cmp_u32(const void* a, const void* b) {
	uint32_t x = *(const uint32_t*) a, y = *(const uint32_t*) b;
	return x < y ? -1 : x > y;
}

void dm_gain_of(const uint32_t* bits, const dm_sample* samples, size_t ns, dm_gain* g) {
	memset(g, 0, sizeof *g);
	gain_fast(bits, samples, ns, &g->saved, &g->wins);
	uint32_t* f = malloc((g->wins ? g->wins : 1) * sizeof *f);
	if (!f) return;
	size_t n = 0;
	for (size_t i = 0; i < ns; i++) {
		if (bits[i] != UINT32_MAX && dm_dsl_bytes(bits[i]) < (int) samples[i].best_cost)
			f[n++] = samples[i].family;
	}
	qsort(f, n, sizeof *f, cmp_u32);
	for (size_t i = 0; i < n; i++) g->families += i == 0 || f[i] != f[i - 1];
	free(f);
}

static int prog_bytes(const dm_dsl* p) {
	uint8_t b[64];
	size_t st, th;
	int n = dm_dsl_encode(p, b, sizeof b, &st, &th);
	return n > 0 ? n : 1 << 20;
}

// smaller programs sort first: bytes, then ops
static uint64_t size_key(const dm_dsl* p) {
	int ops = dm_dsl_nops(p);
	return ((uint64_t) prog_bytes(p) << 8) | (uint64_t) (ops > 255 ? 255 : ops);
}

// #endregion

// #region state

#define MAXN 12
#define NWIDTH 4
#define CELLS (1u << 23)
#define ENUM_BATCH 8192
#define SEEN_CAP ((size_t) 1 << 25)
#define SET_TRAIN 0
#define SET_PROBE 1
#define SET_PRE 2

typedef struct form {
	int arity, la, lb, lc;
} form;

struct dm_search {
	dm_search_cfg cfg;
	dm_rng rng;
	dm_sample* train;
	size_t ntrain, nprobe, npre;
	int gpu_ok;
	double attach_ms;
	dm_cand* pop;
	size_t npop, cap_pop;
	u64set seen, seen_evo; // programs the enumeration reached, programs the evolution tried
	fpmap fps, fpt;
	dm_frontier_pt* front;
	size_t nfront, cap_front;
	dm_dsl* lv[NWIDTH][MAXN];
	size_t nlv[NWIDTH][MAXN], caplv[NWIDTH][MAXN], old_len[NWIDTH][MAXN];
	form* forms[MAXN];
	size_t nforms[MAXN];
	int lag_cap, e_done, e_wi, e_n, e_form;
	uint64_t e_idx;
	uint64_t generation, gen_since_widen, evaluated, page_evals, unit_ctr;
	double elapsed, last_ckpt;
	int64_t best_gain, best_cover, last_improve;
	uint32_t* bits;
	size_t bits_cap;
	dm_cand* pend;
	size_t npend, cap_pend;
	// promotion: the validation batch's share of the validation split, and the best candidates
	// checked
	double promote_scale;
	uint32_t need_pages;
	struct {
		dm_dsl d;
		int64_t net;
		uint32_t wins, families;
	} promo[5];
	size_t npromo;
};

uint32_t dm_promote_need(int promote_pages, double scale) {
	if (scale <= 0 || scale >= 1) return (uint32_t) promote_pages;
	uint32_t floor_n = promote_pages < 30 ? (uint32_t) promote_pages : 30;
	double v = ceil((double) promote_pages * scale);
	return v < floor_n ? floor_n : (uint32_t) v;
}

static void promo_note(dm_search* s, const dm_dsl* d, int64_t net, uint32_t wins, uint32_t fams) {
	size_t i = s->npromo < 5 ? s->npromo++ : 5;
	while (i > 0 && s->promo[i - 1].net < net) {
		if (i < 5) s->promo[i] = s->promo[i - 1];
		i--;
	}
	if (i < 5) {
		s->promo[i].d = *d;
		s->promo[i].net = net;
		s->promo[i].wins = wins;
		s->promo[i].families = fams;
	}
}

void dm_search_cfg_defaults(dm_search_cfg* c) {
	memset(c, 0, sizeof *c);
	c->seed = 1;
	c->beam = 4096;
	c->probe = 256;
	c->prefilter = 48;
	c->enum_max = 5;
	c->level_cap = 100000;
	c->children = 2048;
	c->use_gpu = 1;
	c->nthreads = 2;
	c->cpu_path = DM_PATH_AUTO;
	c->widths = 15;
	c->lag_start = 8;
	c->lag_max = 64;
	c->widen_after = 50;
	c->promote_pages = 2000;
	c->promote_families = 20;
	c->gpu_mem_cap = 8ull << 30;
	c->ckpt_every_s = 900;
}

static void make_forms(dm_search* s) {
	for (int n = 2; n <= s->cfg.enum_max; n++) {
		size_t cap = 64, k = 0;
		form* f = malloc(cap * sizeof *f);
		if (!f) return;
		for (int la = 1; la <= n - 2; la++) f[k++] = (form){2, la, n - 1 - la, 0};
		for (int la = 1; la <= n - 4 + 1; la++) {
			for (int lb = 1; la + lb <= n - 2; lb++) {
				int lc = n - 1 - la - lb;
				if (lc >= 1 && k + 1 < cap) f[k++] = (form){3, la, lb, lc};
			}
		}
		s->forms[n] = f;
		s->nforms[n] = k;
	}
}

// the GPU's sample slots are global: the search that loaded them last owns them, and a search that
// finds another one there loads its own sets again before it screens
static const dm_search* gpu_owner;

// 0 when the search now owns the GPU slots (gpu_ok set), nonzero with err filled when it cannot
static int gpu_attach(dm_search* s, dm_error* err) {
	double t0 = now_s();
	int rc = dm_gpu_init(s->cfg.gpu_mem_cap, err);
	if (!rc) rc = dm_gpu_load(SET_TRAIN, s->train, s->ntrain, err);
	if (!rc) rc = dm_gpu_load(SET_PROBE, s->train, s->nprobe, err);
	if (!rc) rc = dm_gpu_load(SET_PRE, s->train, s->npre, err);
	s->attach_ms = (now_s() - t0) * 1000.0;
	s->gpu_ok = rc == DM_OK;
	if (s->gpu_ok) gpu_owner = s;
	return rc;
}

dm_search* dm_search_new(const dm_search_cfg* cfg, dm_sample* train, size_t ntrain) {
	dm_search* s = calloc(1, sizeof *s);
	if (!s) return NULL;
	s->cfg = *cfg;
	if (s->cfg.enum_max > MAXN - 1) s->cfg.enum_max = MAXN - 1;
	if (s->cfg.enum_max < 1) s->cfg.enum_max = 1;
	if (!s->cfg.widths) s->cfg.widths = 15;
	if (s->cfg.beam < 16) s->cfg.beam = 16;
	dm_rng_seed(&s->rng, cfg->seed);
	s->train = train;
	s->ntrain = ntrain;
	s->nprobe = (size_t) cfg->probe < ntrain ? (size_t) cfg->probe : ntrain;
	s->npre = (size_t) cfg->prefilter < s->nprobe ? (size_t) cfg->prefilter : s->nprobe;
	s->lag_cap = cfg->lag_start;
	make_forms(s);
	if (cfg->use_gpu) {
		dm_error e = {0};
		if (gpu_attach(s, &e)) dm_log(DM_LOG_WARN, "discovery: gpu not used (%s)", e.msg);
	}
	return s;
}

void dm_search_free(dm_search* s) {
	if (!s) return;
	for (int w = 0; w < NWIDTH; w++) {
		for (int n = 0; n < MAXN; n++) free(s->lv[w][n]);
	}
	for (int n = 0; n < MAXN; n++) free(s->forms[n]);
	for (size_t i = 0; i < s->npop; i++) free(s->pop[i].row);
	for (size_t i = 0; i < s->npend; i++) free(s->pend[i].row);
	free(s->pop);
	free(s->seen.k);
	free(s->seen_evo.k);
	fpmap_free(&s->fps);
	fpmap_free(&s->fpt);
	free(s->front);
	free(s->bits);
	free(s->pend);
	if (gpu_owner == s) {
		dm_gpu_shutdown();
		gpu_owner = NULL;
	}
	free(s);
}

size_t dm_search_pop(const dm_search* s, dm_cand** out) {
	*out = s->pop;
	return s->npop;
}

size_t dm_search_frontier(const dm_search* s, const dm_frontier_pt** out) {
	*out = s->front;
	return s->nfront;
}

double dm_search_elapsed(const dm_search* s) {
	return s->elapsed;
}

uint64_t dm_search_evaluated(const dm_search* s) {
	return s->evaluated;
}

uint64_t dm_search_page_evals(const dm_search* s) {
	return s->page_evals;
}

int64_t dm_search_last_improvement(const dm_search* s) {
	return s->last_improve;
}

int dm_search_enum_done(const dm_search* s) {
	return s->e_done;
}

int dm_search_gpu_active(const dm_search* s) {
	return s->gpu_ok;
}

double dm_search_attach_ms(const dm_search* s) {
	return s->attach_ms;
}

int dm_search_gpu_owner(const dm_search* s) {
	return gpu_owner == s;
}

// #endregion

// #region probe order

typedef struct fo {
	uint32_t family, rnd;
	uint64_t fk; // random rank of the family, so a short probe is not the lowest family ids
	size_t idx;
} fo;

static int cmp_fo(const void* a, const void* b) {
	const fo *x = a, *y = b;
	if (x->fk != y->fk) return x->fk < y->fk ? -1 : 1;
	if (x->family != y->family) return x->family < y->family ? -1 : 1;
	return x->rnd < y->rnd ? -1 : x->rnd > y->rnd;
}

// round robin over families, so the probe set covers as many families as the pool has
void dm_search_order_probe(dm_sample* train, size_t ntrain, int probe, uint64_t seed) {
	if (ntrain < 2) return;
	dm_rng r;
	dm_rng_seed(&r, seed ^ 0x51ed);
	fo* o = malloc(ntrain * sizeof *o);
	size_t* order = malloc(ntrain * sizeof *order);
	uint8_t* used = calloc(ntrain, 1);
	if (!o || !order || !used) goto done;
	for (size_t i = 0; i < ntrain; i++) {
		dm_rng fr;
		dm_rng_seed(&fr, seed ^ ((uint64_t) train[i].family << 20) ^ 0xfa11);
		o[i] = (fo){train[i].family, (uint32_t) (dm_rng_next(&r) >> 32), dm_rng_next(&fr), i};
	}
	qsort(o, ntrain, sizeof *o, cmp_fo);
	size_t n = 0, lim = (size_t) probe < ntrain ? (size_t) probe : ntrain;
	for (size_t round = 0; n < lim; round++) {
		int any = 0;
		for (size_t i = 0, pos = 0; i < ntrain && n < lim; i++) {
			if (i == 0 || o[i].family != o[i - 1].family) pos = 0;
			if (pos == round) {
				order[n++] = o[i].idx;
				used[o[i].idx] = 1;
				any = 1;
			}
			pos++;
		}
		if (!any) break;
	}
	size_t front = n;
	for (size_t i = 0; i < ntrain; i++) {
		if (!used[i]) order[n++] = i;
	}
	(void) front;
	dm_sample* tmp = malloc(ntrain * sizeof *tmp);
	if (tmp) {
		for (size_t i = 0; i < ntrain; i++) tmp[i] = train[order[i]];
		memcpy(train, tmp, ntrain * sizeof *tmp);
		free(tmp);
	}
done:
	free(o);
	free(order);
	free(used);
}

// #endregion

// #region screening

static int screen_set(dm_search* s, int set, const dm_dsl* progs, size_t np, uint32_t* bits) {
	size_t ns = set == SET_PROBE ? s->nprobe : set == SET_PRE ? s->npre : s->ntrain;
	dm_error e = {0};
	if (s->gpu_ok && gpu_owner != s && gpu_attach(s, &e))
		dm_log(DM_LOG_WARN, "discovery: gpu attach failed (%s), falling back to the CPU", e.msg);
	if (s->gpu_ok) {
		if (dm_gpu_screen(set, progs, np, bits, &e) == DM_OK) return DM_OK;
		dm_log(DM_LOG_WARN, "discovery: gpu screen failed (%s), falling back to the CPU", e.msg);
		s->gpu_ok = 0;
	}
	return dm_screen_cpu(s->cfg.cpu_path, s->cfg.nthreads, progs, np, s->train, ns, bits);
}

static int need_bits(dm_search* s, size_t cells) {
	if (cells <= s->bits_cap) return DM_OK;
	uint32_t* nb = realloc(s->bits, cells * sizeof *nb);
	if (!nb) return DM_ENOMEM;
	s->bits = nb;
	s->bits_cap = cells;
	return DM_OK;
}

int dm_search_screen_train(dm_search* s, const dm_dsl* progs, size_t np, uint32_t* bits) {
	size_t chunk = CELLS / (s->ntrain ? s->ntrain : 1);
	if (!chunk) chunk = 1;
	for (size_t a = 0; a < np; a += chunk) {
		size_t b = a + chunk < np ? a + chunk : np;
		int rc = screen_set(s, SET_TRAIN, progs + a, b - a, bits + a * s->ntrain);
		if (rc) return rc;
	}
	return DM_OK;
}

// #endregion

// #region population

static int cmp_cand(const void* a, const void* b) {
	const dm_cand *x = a, *y = b;
	if (x->gain != y->gain) return x->gain > y->gain ? -1 : 1;
	return x->hash < y->hash ? -1 : x->hash > y->hash;
}

static int dominated(const dm_frontier_pt* a, int64_t gain, uint32_t nops) {
	return a->gain >= gain && a->nops <= nops && (a->gain > gain || a->nops < nops);
}

static int front_add(dm_search* s, const dm_cand* c) {
	for (size_t i = 0; i < s->nfront; i++) {
		if (dominated(&s->front[i], c->gain, c->nops)) return 0;
		if (s->front[i].gain == c->gain && s->front[i].nops == c->nops) return 0;
	}
	size_t k = 0;
	for (size_t i = 0; i < s->nfront; i++) {
		if (!(c->gain >= s->front[i].gain && c->nops <= s->front[i].nops))
			s->front[k++] = s->front[i];
	}
	s->nfront = k;
	if (s->nfront == s->cap_front) {
		size_t nc = s->cap_front ? s->cap_front * 2 : 64;
		dm_frontier_pt* nf = realloc(s->front, nc * sizeof *nf);
		if (!nf) return 0;
		s->front = nf;
		s->cap_front = nc;
	}
	dm_frontier_pt* f = &s->front[s->nfront++];
	memset(f, 0, sizeof *f);
	f->d = c->d;
	f->gain = c->gain;
	f->nops = c->nops;
	return 1;
}

static int pend_push(
	dm_search* s, const dm_dsl* d, int64_t gain, uint32_t wins, uint64_t fp, const uint32_t* bits
) {
	uint16_t* row = malloc((s->ntrain ? s->ntrain : 1) * sizeof *row);
	if (!row) return DM_ENOMEM;
	for (size_t i = 0; i < s->ntrain; i++) {
		int cb = bits[i] == UINT32_MAX ? 0xFFFF : dm_dsl_bytes(bits[i]);
		row[i] = (uint16_t) (cb > 0xFFFE ? 0xFFFE : cb);
	}
	if (s->npend == s->cap_pend) {
		size_t nc = s->cap_pend ? s->cap_pend * 2 : 1024;
		dm_cand* np = realloc(s->pend, nc * sizeof *np);
		if (!np) {
			free(row);
			return DM_ENOMEM;
		}
		s->pend = np;
		s->cap_pend = nc;
	}
	dm_cand* c = &s->pend[s->npend++];
	memset(c, 0, sizeof *c);
	c->row = row;
	c->d = *d;
	c->hash = dm_dsl_hash(d);
	c->gain = gain;
	c->wins = wins;
	c->fp = fp;
	c->nops = (uint32_t) dm_dsl_nops(d);
	c->seen_at = (int64_t) s->evaluated;
	c->fresh = 1;
	return DM_OK;
}

static int cmp_own(const void* a, const void* b) {
	const dm_cand *x = a, *y = b;
	if (x->own != y->own) return x->own > y->own ? -1 : 1;
	return cmp_cand(a, b);
}

typedef struct fpi {
	uint64_t fp, sk;
	size_t i;
} fpi;

static int cmp_fpi(const void* a, const void* b) {
	const fpi *x = a, *y = b;
	if (x->fp != y->fp) return x->fp < y->fp ? -1 : 1;
	if (x->sk != y->sk) return x->sk < y->sk ? -1 : 1;
	return x->i < y->i ? -1 : x->i > y->i;
}

// of the programs that score the same on every train sample, only the smallest stays
static void drop_neutral(dm_search* s) {
	size_t n = s->npop;
	fpi* f = malloc(n * sizeof *f);
	uint8_t* drop = calloc(n ? n : 1, 1);
	if (!f || !drop) {
		free(f);
		free(drop);
		return;
	}
	for (size_t i = 0; i < n; i++) f[i] = (fpi){s->pop[i].fp, size_key(&s->pop[i].d), i};
	qsort(f, n, sizeof *f, cmp_fpi);
	for (size_t i = 1; i < n; i++) {
		if (f[i].fp && f[i].fp == f[i - 1].fp) drop[f[i].i] = 1;
	}
	size_t k = 0;
	for (size_t i = 0; i < n; i++) {
		if (drop[i]) {
			free(s->pop[i].row);
			continue;
		}
		s->pop[k++] = s->pop[i];
	}
	s->npop = k;
	free(f);
	free(drop);
}

static int pop_flush(dm_search* s) {
	if (!s->npend) return DM_OK;
	int improved = 0;
	for (size_t i = 0; i < s->npend; i++) improved |= front_add(s, &s->pend[i]);
	size_t need = s->npop + s->npend;
	if (need > s->cap_pop) {
		dm_cand* np = realloc(s->pop, need * sizeof *np);
		if (!np) return DM_ENOMEM;
		s->pop = np;
		s->cap_pop = need;
	}
	memcpy(s->pop + s->npop, s->pend, s->npend * sizeof *s->pop);
	s->npop = need;
	s->npend = 0;
	drop_neutral(s);
	qsort(s->pop, s->npop, sizeof *s->pop, cmp_cand);
	// survival by niche: a program ranks by the bytes it saves on the samples where it is the
	// cheapest of the population, so a specialist for one kind of memory is not crowded out by
	// thousands of near copies of the best generalist
	size_t nt = s->ntrain;
	uint16_t* best = malloc((nt ? nt : 1) * sizeof *best);
	uint32_t* owner = malloc((nt ? nt : 1) * sizeof *owner);
	if (!best || !owner) {
		free(best);
		free(owner);
		return DM_ENOMEM;
	}
	for (size_t i = 0; i < nt; i++) {
		best[i] = s->train[i].best_cost;
		owner[i] = UINT32_MAX;
	}
	for (size_t c = 0; c < s->npop; c++) {
		const uint16_t* r = s->pop[c].row;
		s->pop[c].own = 0;
		if (!r) continue;
		for (size_t i = 0; i < nt; i++) {
			if (r[i] < best[i]) {
				best[i] = r[i];
				owner[i] = (uint32_t) c;
			}
		}
	}
	int64_t cover = 0;
	for (size_t i = 0; i < nt; i++) {
		if (owner[i] == UINT32_MAX) continue;
		int64_t g = (int64_t) s->train[i].best_cost - best[i];
		s->pop[owner[i]].own += g;
		cover += g;
	}
	free(best);
	free(owner);
	qsort(s->pop, s->npop, sizeof *s->pop, cmp_own);
	for (size_t c = (size_t) s->cfg.beam; c < s->npop; c++) free(s->pop[c].row);
	if (s->npop > (size_t) s->cfg.beam) s->npop = (size_t) s->cfg.beam;
	for (size_t c = 0; c < s->npop; c++) {
		if (s->pop[c].gain > s->best_gain) {
			s->best_gain = s->pop[c].gain;
			improved = 1;
		}
	}
	if (cover > s->best_cover) {
		s->best_cover = cover;
		improved = 1;
	}
	if (improved) s->last_improve = (int64_t) time(NULL);
	return DM_OK;
}

static uint64_t fnv_row(const uint32_t* row, size_t n);

// screens the programs on the whole train batch and queues the ones with a positive net gain
static int score_train(dm_search* s, const dm_dsl* progs, size_t np) {
	size_t nt = s->ntrain, chunk = CELLS / (nt ? nt : 1);
	if (!chunk) chunk = 1;
	if (need_bits(s, chunk * nt)) return DM_ENOMEM;
	for (size_t a = 0; a < np; a += chunk) {
		size_t b = a + chunk < np ? a + chunk : np;
		int rc = screen_set(s, SET_TRAIN, progs + a, b - a, s->bits);
		if (rc) return rc;
		s->page_evals += (b - a) * nt;
		for (size_t i = a; i < b; i++) {
			int64_t sv;
			uint32_t wins;
			gain_fast(s->bits + (i - a) * nt, s->train, nt, &sv, &wins);
			int64_t g = sv - prog_bytes(&progs[i]);
			if (g > 0) {
				// a program with the same scores on every train sample as an earlier one is a
				// neutral variant of it and only enters when it is smaller; pop_flush then drops
				// the larger one
				uint64_t fp = fnv_row(s->bits + (i - a) * nt, nt);
				int fr = fpmap_admit(&s->fpt, fp, size_key(&progs[i]));
				if (fr < 0) return DM_ENOMEM;
				if (fr == 0) continue;
				rc = pend_push(s, &progs[i], g, wins, fp, s->bits + (i - a) * nt);
				if (rc) return rc;
			}
		}
	}
	return DM_OK;
}

// #endregion

// the frontier's gains came from an earlier batch and the incumbent of its day (schema 2 added
// zstd-1): rescore each point on the current batch and keep the ones that still gain
static int rescore_front(dm_search* s) {
	size_t nf = s->nfront, nt = s->ntrain;
	if (!nf || !nt) return DM_OK;
	if (need_bits(s, nt)) return DM_ENOMEM;
	dm_frontier_pt* old = s->front;
	s->front = NULL;
	s->nfront = s->cap_front = 0;
	int rc = DM_OK;
	for (size_t i = 0; i < nf && rc == DM_OK; i++) {
		rc = screen_set(s, SET_TRAIN, &old[i].d, 1, s->bits);
		if (rc) break;
		s->page_evals += nt;
		int64_t sv;
		uint32_t wins;
		gain_fast(s->bits, s->train, nt, &sv, &wins);
		dm_cand c;
		memset(&c, 0, sizeof c);
		c.d = old[i].d;
		c.gain = sv - prog_bytes(&old[i].d);
		c.nops = old[i].nops;
		if (c.gain > 0) front_add(s, &c);
	}
	free(old);
	return rc;
}

// #region enumeration

static const uint64_t CONSTS[7] = {1, 2, 3, 4, 8, 16, ~0ull};

static size_t nleaf(const dm_search* s) {
	return 15 + (size_t) s->lag_cap;
}

static void leaf_at(int w, size_t i, dm_tok* t) {
	memset(t, 0, sizeof *t);
	if (i < 8) {
		t->op = (uint8_t) (i < 4 ? DSL_LC + i : DSL_PAR + (i - 4));
	}
	else if (i < 15) {
		t->op = DSL_CONST;
		t->arg = CONSTS[i - 8] & dm_dsl_mask(w);
	}
	else {
		t->op = DSL_LAG;
		t->arg = i - 14;
	}
}

static int level_push(dm_search* s, int wi, int n, const dm_dsl* p) {
	if (s->nlv[wi][n] >= (size_t) s->cfg.level_cap) return 0;
	if (s->nlv[wi][n] == s->caplv[wi][n]) {
		size_t nc = s->caplv[wi][n] ? s->caplv[wi][n] * 2 : 1024;
		dm_dsl* nl = realloc(s->lv[wi][n], nc * sizeof *nl);
		if (!nl) return DM_ENOMEM;
		s->lv[wi][n] = nl;
		s->caplv[wi][n] = nc;
	}
	s->lv[wi][n][s->nlv[wi][n]++] = *p;
	return 0;
}

static int is_comm(int op) {
	return op == DSL_ADD || op == DSL_XOR || op == DSL_AND || op == DSL_OR || op == DSL_MUL ||
		   op == DSL_MIN || op == DSL_MAX || op == DSL_AVG;
}

static void cat(dm_dsl* p, const dm_dsl* q) {
	memcpy(p->t + p->n, q->t, (size_t) q->n * sizeof(dm_tok));
	p->n = (uint8_t) (p->n + q->n);
}

static void enum_restart(dm_search* s) {
	for (int w = 0; w < NWIDTH; w++) {
		for (int n = 0; n < MAXN; n++) s->old_len[w][n] = s->nlv[w][n];
	}
	s->e_done = 0;
	s->e_wi = s->e_n = 0;
	s->e_n = 1;
	s->e_form = 0;
	s->e_idx = 0;
}

// next programs of the cursor, all of one (width, size); the cursor moves past what it returns
static size_t enum_next(dm_search* s, dm_dsl* out, size_t max, int* wi_out, int* n_out) {
	size_t cnt = 0;
	*wi_out = -1;
	while (cnt < max && !s->e_done) {
		int wi = s->e_wi, n = s->e_n, w = 1 << wi;
		if (wi >= NWIDTH) {
			s->e_done = 1;
			break;
		}
		if (!(s->cfg.widths & (1 << wi)) || n > s->cfg.enum_max) {
			if (cnt) break;
			if (n > s->cfg.enum_max || !(s->cfg.widths & (1 << wi))) {
				s->e_wi++;
				s->e_n = 1;
				s->e_form = 0;
				s->e_idx = 0;
			}
			continue;
		}
		if (*wi_out >= 0 && (*wi_out != wi || *n_out != n)) break;
		*wi_out = wi;
		*n_out = n;
		if (n == 1) {
			if (s->e_idx >= nleaf(s)) {
				s->e_n++;
				s->e_form = 0;
				s->e_idx = 0;
				break;
			}
			dm_dsl* p = &out[cnt++];
			memset(p, 0, sizeof *p);
			p->w = (uint8_t) w;
			p->n = 1;
			leaf_at(w, s->e_idx++, &p->t[0]);
			continue;
		}
		if ((size_t) s->e_form >= s->nforms[n]) {
			s->e_n++;
			s->e_form = 0;
			s->e_idx = 0;
			break;
		}
		const form* f = &s->forms[n][s->e_form];
		size_t na = s->nlv[wi][f->la], nb = s->nlv[wi][f->lb],
			   nc = f->arity == 3 ? s->nlv[wi][f->lc] : 1;
		size_t oa = s->old_len[wi][f->la], ob = s->old_len[wi][f->lb];
		size_t oc = f->arity == 3 ? s->old_len[wi][f->lc] : 1;
		size_t nops = f->arity == 2 ? DSL_MED3 - DSL_ADD : 2;
		size_t total = na * nb * nc * nops;
		if (s->e_idx >= total) {
			s->e_form++;
			s->e_idx = 0;
			continue;
		}
		uint64_t idx = s->e_idx;
		size_t k = idx % nops, rest = idx / nops, ia, ib, ic = 0;
		int op;
		if (f->arity == 2) {
			ib = rest % nb;
			ia = rest / nb;
			op = DSL_ADD + (int) k;
		}
		else {
			ic = rest % nc;
			rest /= nc;
			ib = rest % nb;
			ia = rest / nb;
			op = k ? DSL_SEL : DSL_MED3;
		}
		if (ia < oa && ib < ob && ic < oc) {
			// everything here existed in an earlier stage: jump to the first new third operand
			size_t base = f->arity == 2 ? (ia * nb + ob) : ((ia * nb + ib) * nc + oc);
			if (f->arity == 2 && ib < ob)
				s->e_idx = base * nops;
			else if (f->arity == 3 && ic < oc)
				s->e_idx = base * nops;
			else
				s->e_idx++;
			continue;
		}
		s->e_idx++;
		if (f->arity == 2 && f->la > f->lb && is_comm(op)) continue;
		dm_dsl* p = &out[cnt++];
		memset(p, 0, sizeof *p);
		p->w = (uint8_t) w;
		cat(p, &s->lv[wi][f->la][ia]);
		cat(p, &s->lv[wi][f->lb][ib]);
		if (f->arity == 3) cat(p, &s->lv[wi][f->lc][ic]);
		p->t[p->n++] = (dm_tok){(uint8_t) op, 0};
	}
	return cnt;
}

// keeps first-seen canonical programs that are valid and screenable
static size_t dedupe(dm_search* s, dm_dsl* p, size_t n, int evo) {
	size_t k = 0;
	u64set batch = {0};
	// the sets only save repeated work; past the cap they start over instead of growing for ever
	if (s->seen.n > SEEN_CAP || s->fps.n > SEEN_CAP || s->fpt.n > SEEN_CAP) {
		free(s->seen.k);
		free(s->seen_evo.k);
		fpmap_free(&s->fps);
		fpmap_free(&s->fpt);
		memset(&s->seen, 0, sizeof s->seen);
		memset(&s->seen_evo, 0, sizeof s->seen_evo);
		for (size_t i = 0; i < s->npop; i++) u64set_add(&s->seen_evo, s->pop[i].hash);
	}
	for (size_t i = 0; i < n; i++) {
		if (dm_dsl_canon(&p[i])) continue;
		uint64_t h = dm_dsl_hash(&p[i]);
		// the enumeration must reach every program itself: one the evolution tried is still a
		// building block, so the two keep separate sets; the evolution registers the programs it
		// scored (evo_generation), and a program its cheap screen turned away may come back
		if (evo ? u64set_has(&s->seen, h) || u64set_has(&s->seen_evo, h) ||
					  u64set_add(&batch, h) != 1
				: u64set_add(&s->seen, h) != 1)
			continue;
		p[k++] = p[i];
	}
	free(batch.k);
	return k;
}

static uint64_t fnv_row(const uint32_t* row, size_t n) {
	uint64_t h = 0xcbf29ce484222325ull;
	for (size_t i = 0; i < n; i++) {
		h = (h ^ row[i]) * 0x100000001b3ull;
		h ^= h >> 29;
	}
	return h;
}

// screens a batch on the probe set, drops semantic duplicates, keeps building blocks, scores the
// ones that already win on the probe against the whole train batch
static int absorb(dm_search* s, dm_dsl* progs, size_t np, int wi, int level_n) {
	size_t chunk = CELLS / (s->nprobe ? s->nprobe : 1);
	if (!chunk) chunk = 1;
	if (need_bits(s, chunk * s->nprobe)) return DM_ENOMEM;
	dm_dsl* cand = malloc(chunk * sizeof *cand);
	if (!cand) return DM_ENOMEM;
	int rc = DM_OK;
	for (size_t a = 0; a < np && !rc; a += chunk) {
		size_t b = a + chunk < np ? a + chunk : np, nc = 0;
		rc = screen_set(s, SET_PROBE, progs + a, b - a, s->bits);
		if (rc) break;
		s->evaluated += b - a;
		s->page_evals += (b - a) * s->nprobe;
		for (size_t i = a; i < b; i++) {
			const uint32_t* row = s->bits + (i - a) * s->nprobe;
			uint64_t fp = fnv_row(row, s->nprobe);
			int r = fpmap_admit(&s->fps, fp, size_key(&progs[i]));
			if (r < 0) {
				rc = DM_ENOMEM;
				break;
			}
			if (r == 0) {
				// a leaf is a building block whatever it scores: x2 and x5 do nothing alone
				if (wi >= 0 && level_n == 1 && level_n < s->cfg.enum_max)
					level_push(s, wi, level_n, &progs[i]);
				continue;
			}
			if (wi >= 0 && level_n >= 1 && level_n < s->cfg.enum_max)
				level_push(s, wi, level_n, &progs[i]);
			int64_t sv;
			uint32_t wins;
			gain_fast(row, s->train, s->nprobe, &sv, &wins);
			if (sv - prog_bytes(&progs[i]) > 0) cand[nc++] = progs[i];
		}
		if (!rc && nc) rc = score_train(s, cand, nc);
	}
	free(cand);
	if (!rc) rc = pop_flush(s);
	return rc;
}

// t_end <= 0 runs one batch, so a fixed number of units reproduces a search exactly
static int enum_work(dm_search* s, double t_end) {
	dm_dsl* batch = malloc(ENUM_BATCH * sizeof *batch);
	if (!batch) return DM_ENOMEM;
	int rc = DM_OK, unit = t_end <= 0;
	while (!s->e_done && (unit || now_s() < t_end) && !rc) {
		int wi = -1, n = 0;
		size_t cnt = enum_next(s, batch, ENUM_BATCH, &wi, &n);
		if (!cnt) continue;
		cnt = dedupe(s, batch, cnt, 0);
		if (cnt) rc = absorb(s, batch, cnt, wi, n);
		if (unit) break;
	}
	free(batch);
	return rc;
}

// #endregion

// #region mutation

static int subtree_start(const dm_dsl* p, int j) {
	int need = 1;
	for (int i = j; i >= 0; i--) {
		need += dm_dsl_arity(p->t[i].op) - 1;
		if (need == 0) return i;
	}
	return 0;
}

static int tok_splice(dm_dsl* p, int s0, int e0, const dm_tok* rep, int nrep) {
	int nn = p->n - (e0 - s0 + 1) + nrep;
	if (nn < 1 || nn > DM_DSL_MAXTOK) return 0;
	memmove(p->t + s0 + nrep, p->t + e0 + 1, (size_t) (p->n - e0 - 1) * sizeof(dm_tok));
	memcpy(p->t + s0, rep, (size_t) nrep * sizeof(dm_tok));
	p->n = (uint8_t) nn;
	return 1;
}

static int pick_width(dm_search* s) {
	int ws[NWIDTH], n = 0;
	for (int i = 0; i < NWIDTH; i++) {
		if (s->cfg.widths & (1 << i)) ws[n++] = 1 << i;
	}
	return n ? ws[dm_rng_below(&s->rng, (uint32_t) n)] : 1;
}

static int mutate(dm_search* s, const dm_dsl* in, dm_dsl* out) {
	dm_rng* r = &s->rng;
	*out = *in;
	int n = out->n, w = out->w, j = (int) dm_rng_below(r, (uint32_t) n);
	uint32_t kind = dm_rng_below(r, 100);
	dm_tok t[DM_DSL_MAXTOK];
	if (kind < 30) {
		int leaves[DM_DSL_MAXTOK], nl = 0;
		for (int i = 0; i < n; i++) {
			if (dm_dsl_arity(out->t[i].op) == 0) leaves[nl++] = i;
		}
		dm_dsl_random_leaf(r, w, s->lag_cap, &t[0]);
		out->t[leaves[dm_rng_below(r, (uint32_t) nl)]] = t[0];
		return 1;
	}
	if (kind < 45) {
		int ops[DM_DSL_MAXTOK], no = 0;
		for (int i = 0; i < n; i++) {
			if (dm_dsl_arity(out->t[i].op) >= 2) ops[no++] = i;
		}
		if (!no) return 0;
		int i = ops[dm_rng_below(r, (uint32_t) no)];
		if (dm_dsl_arity(out->t[i].op) == 2)
			out->t[i].op = (uint8_t) (DSL_ADD + dm_rng_below(r, DSL_MED3 - DSL_ADD));
		else
			out->t[i].op = (uint8_t) (dm_rng_below(r, 2) ? DSL_MED3 : DSL_SEL);
		return 1;
	}
	if (kind < 60) {
		int pi[DM_DSL_MAXTOK], np2 = 0;
		for (int i = 0; i < n; i++) {
			if (out->t[i].op == DSL_LAG || out->t[i].op == DSL_CONST) pi[np2++] = i;
		}
		if (!np2) return 0;
		dm_tok* k = &out->t[pi[dm_rng_below(r, (uint32_t) np2)]];
		int64_t d = (int64_t) dm_rng_below(r, 5) - 2;
		if (!d) d = 1;
		if (k->op == DSL_LAG) {
			int64_t v = (int64_t) k->arg + d;
			if (v < 1 || v > s->lag_cap + 4) return 0;
			k->arg = (uint64_t) v;
		}
		else if (dm_rng_below(r, 3) == 0) {
			k->arg ^= 1ull << dm_rng_below(r, (uint32_t) (8 * w));
		}
		else {
			k->arg = (k->arg + (uint64_t) d) & dm_dsl_mask(w);
		}
		return 1;
	}
	if (kind < 75) {
		dm_dsl small;
		dm_dsl_random(r, w, 3, s->lag_cap, &small);
		return tok_splice(out, subtree_start(out, j), j, small.t, small.n);
	}
	if (kind < 85) {
		int leaves[DM_DSL_MAXTOK], nl = 0;
		for (int i = 0; i < n; i++) {
			if (dm_dsl_arity(out->t[i].op) == 0) leaves[nl++] = i;
		}
		int i = leaves[dm_rng_below(r, (uint32_t) nl)];
		t[0] = out->t[i];
		dm_dsl_random_leaf(r, w, s->lag_cap, &t[1]);
		t[2].op = (uint8_t) (DSL_ADD + dm_rng_below(r, DSL_MED3 - DSL_ADD));
		t[2].arg = 0;
		return tok_splice(out, i, i, t, 3);
	}
	if (kind < 97) {
		if (dm_dsl_arity(out->t[j].op) == 0) return 0;
		int a = dm_dsl_arity(out->t[j].op), end = j - 1, pick = (int) dm_rng_below(r, (uint32_t) a);
		int ch_s[3], ch_e[3];
		for (int c = a - 1; c >= 0; c--) {
			ch_e[c] = end;
			ch_s[c] = subtree_start(out, end);
			end = ch_s[c] - 1;
		}
		memcpy(t, out->t + ch_s[pick], (size_t) (ch_e[pick] - ch_s[pick] + 1) * sizeof(dm_tok));
		return tok_splice(out, subtree_start(out, j), j, t, ch_e[pick] - ch_s[pick] + 1);
	}
	out->w = (uint8_t) pick_width(s);
	return out->w != in->w;
}

static int crossover(dm_search* s, const dm_dsl* a, const dm_dsl* b, dm_dsl* out) {
	dm_rng* r = &s->rng;
	*out = *a;
	int ja = (int) dm_rng_below(r, a->n), jb = (int) dm_rng_below(r, b->n);
	int sb = subtree_start(b, jb), sa = subtree_start(a, ja);
	return tok_splice(out, sa, ja, b->t + sb, jb - sb + 1);
}

// the most common residual of a program on one train page becomes a constant correction
static int fit_const(dm_search* s, const dm_dsl* in, dm_dsl* out) {
	if (in->n + 2 > DM_DSL_MAXTOK || !s->ntrain) return 0;
	const dm_sample* x = &s->train[dm_rng_below(&s->rng, (uint32_t) s->ntrain)];
	dm_dsl_ctx c;
	dm_dsl_ctx_of(x, &c);
	int w = in->w, nel = (int) DM_PAGE / w;
	uint64_t m = dm_dsl_mask(w), vals[128];
	for (int i = 0; i < 128; i++) {
		int e = (int) dm_rng_below(&s->rng, (uint32_t) nel);
		uint64_t cu = 0;
		for (int b = 0; b < w; b++) cu |= (uint64_t) x->cur[e * w + b] << (8 * b);
		vals[i] = (cu - dm_dsl_predict_elem(in, &c, x->cur, e)) & m;
	}
	int best = 0;
	uint64_t bv = 0;
	for (int i = 0; i < 128; i++) {
		int cnt = 0;
		for (int j = 0; j < 128; j++) cnt += vals[j] == vals[i];
		if (cnt > best) {
			best = cnt;
			bv = vals[i];
		}
	}
	if (best < 16 || !bv) return 0;
	*out = *in;
	out->t[out->n++] = (dm_tok){DSL_CONST, bv};
	out->t[out->n++] = (dm_tok){DSL_ADD, 0};
	return 1;
}

static const dm_dsl* tournament(dm_search* s) {
	if (!s->npop) return NULL;
	uint32_t a = dm_rng_below(&s->rng, (uint32_t) s->npop),
			 b = dm_rng_below(&s->rng, (uint32_t) s->npop);
	return &s->pop[a < b ? a : b].d;
}

static const dm_dsl* level_pick(dm_search* s) {
	for (int tries = 0; tries < 8; tries++) {
		int wi = -1;
		for (int k = 0; k < 8; k++) {
			int c = (int) dm_rng_below(&s->rng, NWIDTH);
			if (s->cfg.widths & (1 << c)) {
				wi = c;
				break;
			}
		}
		if (wi < 0) return NULL;
		int n = dm_rng_below(&s->rng, 2) ? 3 : 1;
		if (s->nlv[wi][n]) return &s->lv[wi][n][dm_rng_below(&s->rng, (uint32_t) s->nlv[wi][n])];
	}
	return NULL;
}

static int evo_generation(dm_search* s) {
	size_t want = (size_t) s->cfg.children, k = 0, kf = 0;
	// kids then the fitted children: a fit is evidence of its own (the constant was the most common
	// residual of a page), so it skips the cheap screen, which only sees a few families
	dm_dsl* kids = malloc(2 * want * sizeof *kids);
	if (!kids) return DM_ENOMEM;
	dm_dsl* fit = kids + want;
	for (size_t tries = 0; k < want && tries < want * 4; tries++) {
		uint32_t r = dm_rng_below(&s->rng, 100);
		dm_dsl c;
		const dm_dsl* a = tournament(s);
		int ok = 0;
		if (!a || r >= 97) {
			dm_dsl_random(&s->rng, pick_width(s), 7, s->lag_cap, &c);
			ok = 1;
		}
		else if (r < 55) {
			ok = mutate(s, a, &c);
		}
		else if (r < 78) {
			const dm_dsl* b = tournament(s);
			ok = crossover(s, a, b, &c);
		}
		else {
			const dm_dsl* base = dm_rng_below(&s->rng, 2) ? a : level_pick(s);
			ok = base && fit_const(s, base, &c);
			if (ok && dm_dsl_valid(&c) && kf < want) fit[kf++] = c;
			continue;
		}
		if (!ok || !dm_dsl_valid(&c)) continue;
		kids[k] = c;
		k += 1;
	}
	k = dedupe(s, kids, k, 1);
	kf = dedupe(s, fit, kf, 1);
	// cheap screen on the leading probe samples; a few pass anyway so plateaus can be crossed
	if (k || kf) {
		size_t np = s->npre ? s->npre : 1;
		if (need_bits(s, k * np)) {
			free(kids);
			return DM_ENOMEM;
		}
		int rc = k ? screen_set(s, SET_PRE, kids, k, s->bits) : DM_OK;
		if (rc) {
			free(kids);
			return rc;
		}
		s->evaluated += k + kf;
		s->page_evals += k * np;
		size_t m = 0;
		for (size_t i = 0; i < k; i++) {
			int64_t sv;
			uint32_t wins;
			gain_fast(s->bits + i * np, s->train, np, &sv, &wins);
			if (sv > 0 || dm_rng_below(&s->rng, 16) == 0) kids[m++] = kids[i];
		}
		for (size_t i = 0; i < kf; i++) kids[m++] = fit[i];
		for (size_t i = 0; i < m; i++) u64set_add(&s->seen_evo, dm_dsl_hash(&kids[i]));
		if (m) rc = score_train(s, kids, m);
		if (!rc) rc = pop_flush(s);
		if (rc) {
			free(kids);
			return rc;
		}
	}
	free(kids);
	s->generation++;
	s->gen_since_widen++;
	if (s->e_done && s->lag_cap < s->cfg.lag_max &&
		s->gen_since_widen >= (uint64_t) s->cfg.widen_after) {
		s->lag_cap = s->lag_cap * 2 > s->cfg.lag_max ? s->cfg.lag_max : s->lag_cap * 2;
		s->gen_since_widen = 0;
		enum_restart(s);
	}
	return DM_OK;
}

// #endregion

// #region step

static int checkpoint_due(dm_search* s) {
	return s->cfg.ckpt_path[0] && s->cfg.ckpt_every_s > 0 &&
		   now_s() - s->last_ckpt >= s->cfg.ckpt_every_s;
}

int dm_search_step(dm_search* s, double budget_s) {
	int unit = budget_s <= 0;
	double t0 = now_s(), t_end = unit ? 0 : t0 + budget_s;
	if (!s->last_ckpt) s->last_ckpt = t0;
	if (!s->generation && !s->evaluated && !s->e_done && !s->e_n) enum_restart(s);
	int rc = DM_OK;
	while ((unit || now_s() < t_end) && !rc) {
		// while the enumeration runs, every fourth unit (or a generation after each 4 s of
		// enumeration) goes to the evolutionary search, so fitted constants appear early
		if (!s->e_done) {
			if (unit) {
				if (s->npop && (s->unit_ctr++ & 3) == 3)
					rc = evo_generation(s);
				else
					rc = enum_work(s, 0);
			}
			else {
				double stop = now_s() + 4;
				rc = enum_work(s, stop < t_end ? stop : t_end);
				if (!rc && s->npop && now_s() < t_end) rc = evo_generation(s);
			}
		}
		else {
			rc = evo_generation(s);
		}
		if (unit) break;
		if (checkpoint_due(s)) {
			dm_error e;
			s->elapsed += now_s() - t0;
			t0 = now_s();
			if (dm_search_save(s, s->cfg.ckpt_path, &e))
				dm_log(DM_LOG_WARN, "discovery: checkpoint failed (%s)", e.msg);
			s->last_ckpt = now_s();
		}
	}
	s->elapsed += now_s() - t0;
	return rc;
}

// #endregion

// #region checkpoint

static void put64(dm_buf* b, uint64_t v) {
	dm_buf_put(b, &v, 8);
}

static void put_dsl(dm_buf* b, const dm_dsl* d) {
	uint8_t h[2] = {d->w, d->n};
	dm_buf_put(b, h, 2);
	for (int i = 0; i < d->n; i++) {
		dm_buf_put(b, &d->t[i].op, 1);
		put64(b, d->t[i].arg);
	}
}

int dm_search_save(const dm_search* s, const char* path, dm_error* err) {
	dm_buf b = {0};
	dm_buf_put(&b, "DMSRCH01", 8);
	put64(&b, s->cfg.seed);
	put64(&b, s->rng.s);
	put64(&b, s->generation);
	put64(&b, s->evaluated);
	put64(&b, s->page_evals);
	put64(&b, (uint64_t) s->last_improve);
	put64(&b, (uint64_t) s->best_gain);
	put64(&b, (uint64_t) s->lag_cap);
	put64(&b, (uint64_t) s->e_done);
	double el = s->elapsed;
	dm_buf_put(&b, &el, 8);
	put64(&b, s->npop);
	for (size_t i = 0; i < s->npop; i++) {
		put_dsl(&b, &s->pop[i].d);
		put64(&b, (uint64_t) s->pop[i].gain);
		put64(&b, s->pop[i].wins);
	}
	put64(&b, s->nfront);
	for (size_t i = 0; i < s->nfront; i++) {
		put_dsl(&b, &s->front[i].d);
		put64(&b, (uint64_t) s->front[i].gain);
		double dn = s->front[i].decode_ns;
		dm_buf_put(&b, &dn, 8);
	}
	int rc = dm_write_file(path, b.p, b.n, err);
	dm_buf_free(&b);
	return rc;
}

typedef struct rd {
	const uint8_t* p;
	size_t n, pos;
	int bad;
} rd;

static uint64_t get64(rd* r) {
	uint64_t v = 0;
	if (r->pos + 8 > r->n) {
		r->bad = 1;
		return 0;
	}
	memcpy(&v, r->p + r->pos, 8);
	r->pos += 8;
	return v;
}

static int get_dsl(rd* r, dm_dsl* d) {
	memset(d, 0, sizeof *d);
	if (r->pos + 2 > r->n) return r->bad = 1;
	d->w = r->p[r->pos++];
	d->n = r->p[r->pos++];
	if (d->n > DM_DSL_MAXTOK) return r->bad = 1;
	for (int i = 0; i < d->n; i++) {
		if (r->pos + 9 > r->n) return r->bad = 1;
		d->t[i].op = r->p[r->pos++];
		d->t[i].arg = get64(r);
	}
	return dm_dsl_valid(d) ? 0 : (r->bad = 1);
}

int dm_search_resume(dm_search* s, dm_error* err) {
	FILE* f = fopen(s->cfg.ckpt_path, "rb");
	if (!f) return 0;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz < 16 || sz > (64 << 20)) {
		fclose(f);
		return dm_err_set(err, DM_EINVAL, "checkpoint size %ld", sz);
	}
	uint8_t* buf = malloc((size_t) sz);
	if (!buf || fread(buf, 1, (size_t) sz, f) != (size_t) sz) {
		free(buf);
		fclose(f);
		return dm_err_set(err, DM_EIO, "checkpoint read");
	}
	fclose(f);
	rd r = {buf, (size_t) sz, 8, 0};
	if (memcmp(buf, "DMSRCH01", 8)) {
		free(buf);
		return dm_err_set(err, DM_EINVAL, "checkpoint magic");
	}
	uint64_t seed = get64(&r), rs = get64(&r), gen = get64(&r), ev = get64(&r), pe = get64(&r);
	int64_t li = (int64_t) get64(&r), bg = (int64_t) get64(&r);
	uint64_t lagc = get64(&r), ed = get64(&r);
	double el = 0;
	if (r.pos + 8 <= r.n) {
		memcpy(&el, r.p + r.pos, 8);
		r.pos += 8;
	}
	else {
		r.bad = 1;
	}
	uint64_t np = get64(&r);
	if (r.bad || np > (uint64_t) s->cfg.beam * 4 || np * 26 > r.n - r.pos) {
		free(buf);
		return dm_err_set(err, DM_EINVAL, "checkpoint header");
	}
	dm_cand* pop = calloc(np ? np : 1, sizeof *pop);
	size_t got = 0;
	for (uint64_t i = 0; pop && i < np; i++) {
		dm_cand c;
		memset(&c, 0, sizeof c);
		if (get_dsl(&r, &c.d)) break;
		c.gain = (int64_t) get64(&r);
		c.wins = (uint32_t) get64(&r);
		c.hash = dm_dsl_hash(&c.d);
		c.nops = (uint32_t) dm_dsl_nops(&c.d);
		c.fresh = 1;
		pop[got++] = c;
	}
	uint64_t nf = r.bad ? 0 : get64(&r);
	dm_frontier_pt* fr = NULL;
	size_t gotf = 0;
	if (!r.bad && nf <= 4096) fr = calloc(nf ? nf : 1, sizeof *fr);
	for (uint64_t i = 0; fr && !r.bad && i < nf; i++) {
		dm_frontier_pt p;
		memset(&p, 0, sizeof p);
		if (get_dsl(&r, &p.d)) break;
		p.gain = (int64_t) get64(&r);
		if (r.pos + 8 > r.n) break;
		memcpy(&p.decode_ns, r.p + r.pos, 8);
		r.pos += 8;
		p.nops = (uint32_t) dm_dsl_nops(&p.d);
		fr[gotf++] = p;
	}
	free(buf);
	if (!pop || got != np || r.bad) {
		free(pop);
		free(fr);
		return dm_err_set(err, DM_EINVAL, "checkpoint body");
	}
	(void) seed;
	free(s->pop);
	s->pop = pop;
	s->npop = s->cap_pop = got;
	free(s->front);
	s->front = fr;
	s->nfront = s->cap_front = gotf;
	s->rng.s = rs ? rs : 1;
	s->generation = gen;
	s->evaluated = ev;
	s->page_evals = pe;
	s->last_improve = li;
	s->best_gain = bg;
	s->lag_cap = lagc >= 1 && lagc <= (uint64_t) s->cfg.lag_max ? (int) lagc : s->cfg.lag_start;
	s->e_done = ed != 0;
	s->elapsed = el;
	for (size_t i = 0; i < s->npop; i++) u64set_add(&s->seen_evo, s->pop[i].hash);
	// gains were measured on an earlier batch: rescore on the current one
	if (s->npop && s->ntrain) {
		dm_dsl* progs = malloc(s->npop * sizeof *progs);
		dm_cand* old = s->pop;
		size_t n = s->npop;
		if (progs) {
			for (size_t i = 0; i < n; i++) progs[i] = old[i].d;
			s->pop = NULL;
			s->npop = s->cap_pop = 0;
			score_train(s, progs, n);
			free(progs);
			free(old);
			pop_flush(s);
		}
	}
	rescore_front(s);
	if (!s->e_done) enum_restart(s);
	return 1;
}

// #endregion

int dm_search_inject_internal(dm_search* s, const dm_dsl* progs, size_t np) {
	int rc = score_train(s, progs, np);
	return rc ? rc : pop_flush(s);
}

size_t dm_search_dedupe_internal(dm_search* s, dm_dsl* progs, size_t np, int evo) {
	return dedupe(s, progs, np, evo);
}

int dm_search_absorb_internal(dm_search* s, dm_dsl* progs, size_t np, int wi, int level_n) {
	return absorb(s, progs, np, wi, level_n);
}

size_t dm_search_level_size_internal(const dm_search* s, int wi, int level_n) {
	return s->nlv[wi][level_n];
}

// #region promotion

int dm_search_promote(
	dm_search* s, const dm_sample* val, size_t nval, size_t maxcheck, dm_catalog_entry** out,
	size_t* nout
) {
	*out = NULL;
	*nout = 0;
	size_t nc = s->npop < maxcheck ? s->npop : maxcheck;
	if (!nc || !nval) return DM_OK;
	dm_dsl* progs = malloc(nc * sizeof *progs);
	uint32_t* bits = malloc(nc * nval * sizeof *bits);
	dm_catalog_entry* ent = calloc(nc, sizeof *ent);
	if (!progs || !bits || !ent) {
		free(progs);
		free(bits);
		free(ent);
		return DM_ENOMEM;
	}
	for (size_t i = 0; i < nc; i++) progs[i] = s->pop[i].d;
	int rc = dm_screen_cpu(s->cfg.cpu_path, s->cfg.nthreads, progs, nc, val, nval, bits);
	size_t ne = 0;
	// promote_pages (2000) counts pages on the whole validation split; one batch of up to 2,048
	// samples held them to winning ~98% of it, so nothing was ever promoted in run 1's first day
	uint32_t need = dm_promote_need(s->cfg.promote_pages, s->promote_scale);
	s->need_pages = need;
	s->npromo = 0;
	for (size_t i = 0; !rc && i < nc; i++) {
		dm_gain g;
		dm_gain_of(bits + i * nval, val, nval, &g);
		uint8_t b[64];
		size_t st = 0, th = 0;
		dm_dsl_encode(&progs[i], b, sizeof b, &st, &th);
		int64_t net = g.saved - (int64_t) (st + th);
		promo_note(s, &progs[i], net, g.wins, g.families);
		if (net <= 0 || g.wins < need || g.families < (uint32_t) s->cfg.promote_families) continue;
		dm_catalog_entry* e = &ent[ne];
		e->d = progs[i];
		e->gain_train = s->pop[i].gain;
		e->gain_val = net;
		e->wins_val = g.wins;
		e->families_val = g.families;
		e->bytes_program = st;
		e->bytes_theta = th;
		if (dm_verify_program(&progs[i], val, nval, &e->v) != DM_OK) continue;
		for (size_t k = 0; k < s->nfront; k++) {
			if (dm_dsl_hash(&s->front[k].d) == s->pop[i].hash)
				s->front[k].decode_ns = e->v.decode_ns;
		}
		ne++;
	}
	free(progs);
	free(bits);
	if (rc || !ne) {
		free(ent);
		return rc;
	}
	*out = ent;
	*nout = ne;
	return DM_OK;
}

// #endregion

// #region release families

int dm_family_is_release(uint32_t family) {
	uint64_t h = (uint64_t) family * 0x9E3779B97F4A7C15ull;
	h ^= h >> 32;
	h *= 0xD6E8FEB86659FD93ull;
	return (int) ((h >> 40) & 1);
}

// #endregion

// #region the scheduler entry

enum
{
	T_RESIDUAL,
	T_LAB,
	T_ACCESS,
	T_MUTATION,
	NT
};
#define NPOOLS 3 // residual, access and mutation take turns; the lab keeps its own slot

typedef struct tickst {
	char root[PATH_MAX], dir[PATH_MAX];
	int lab, live, kind;
	dm_search* s;
	dm_sample *train, *val;
	size_t ntrain, nval;
	double val_split_est; // validation samples in the whole pool, estimated while loading
	uint64_t epoch;
	double last_promote;
	// the Q4 stratum of the residual batch
	uint32_t* q4;
	size_t nq4, ntrain_q4;
	uint8_t* val_q4;
	// pool searches: the pool's weights, splits and families, the batch weights, the release batch
	float *pw, *wval, *wrel;
	uint8_t* psplit;
	uint32_t* pfam;
	dm_sample* rel;
	size_t nrel;
	dm_pool_info info;
	char sig[65];
	double credit, retry_at, epoch_at, seed_elapsed, own_s;
	uint64_t seed_evaluated, turns;
} tickst;

static tickst TS[NT];
static struct {
	double step_s, promote_s, ckpt_s, idle_s;
	size_t train_batch, val_batch;
	int share[NPOOLS];
	int small;
} knobs = {60, 600, 900, 5, 4096, 2048, {50, 30, 20}, 0};

#define JUDGE_PAGES 1024 // promotion pages the restart rules judge per epoch
#define RESTART_EVAL 16  // programs the restart rules judge per epoch
#define POOL_RETRY_S 300

void dm_discovery_internal_knobs(double step_s, double promote_s, double ckpt_s, double idle_s) {
	knobs.step_s = step_s;
	knobs.promote_s = promote_s;
	knobs.ckpt_s = ckpt_s;
	knobs.idle_s = idle_s;
}

void dm_discovery_internal_batches(size_t train, size_t val) {
	knobs.train_batch = train ? train : 4096;
	knobs.val_batch = val ? val : 2048;
}

void dm_discovery_internal_small(int on) {
	knobs.small = on;
}

void dm_discovery_set_shares(int residual, int access, int mutation) {
	knobs.share[0] = residual < 0 ? 0 : residual;
	knobs.share[1] = access < 0 ? 0 : access;
	knobs.share[2] = mutation < 0 ? 0 : mutation;
}

static void tick_free_load(tickst* t) {
	free(t->train);
	free(t->val);
	free(t->q4);
	free(t->val_q4);
	free(t->pw);
	free(t->wval);
	free(t->wrel);
	free(t->psplit);
	free(t->pfam);
	free(t->rel);
	t->train = t->val = t->rel = NULL;
	t->q4 = NULL;
	t->val_q4 = t->psplit = NULL;
	t->pw = t->wval = t->wrel = NULL;
	t->pfam = NULL;
	t->ntrain = t->nval = t->nrel = t->nq4 = 0;
}

static void tick_reset(tickst* t) {
	dm_search_free(t->s);
	tick_free_load(t);
	memset(t, 0, sizeof *t);
}

void dm_discovery_internal_reset(void) {
	for (int i = 0; i < NT; i++) tick_reset(&TS[i]);
}

void dm_discovery_internal_loaded(int lab, size_t* nval, size_t* nrelease) {
	const tickst* t = &TS[lab != 0];
	*nval = t->nval;
	*nrelease = 0;
	for (size_t i = 0; i < t->nval; i++)
		*nrelease += (size_t) dm_family_is_release(t->val[i].family);
}

// the batch of tick slot idx (0 residual, 1 lab, 2 access, 3 mutation); returns 1 when it is live
int dm_discovery_internal_batch(
	int idx, const dm_sample** train, size_t* ntrain, const dm_sample** val, size_t* nval,
	size_t* ntrain_q4
) {
	const tickst* t = &TS[idx];
	*train = t->train;
	*ntrain = t->ntrain;
	*val = t->val;
	*nval = t->nval;
	*ntrain_q4 = t->ntrain_q4;
	return t->live;
}

int dm_discovery_internal_stats(
	int idx, double* credit, double* own_s, uint64_t* turns, uint64_t* epoch
) {
	const tickst* t = &TS[idx];
	*credit = t->credit;
	*own_s = t->own_s;
	*turns = t->turns;
	*epoch = t->epoch;
	return t->live;
}

dm_search* dm_discovery_internal_search(int idx) {
	return TS[idx].s;
}

// #region state file

static uint64_t json_u64(const char* b, const char* key) {
	const char* q = strstr(b, key);
	return q ? strtoull(q + strlen(key), NULL, 10) : 0;
}

static double json_dbl(const char* b, const char* key) {
	const char* q = strstr(b, key);
	return q ? strtod(q + strlen(key), NULL) : 0;
}

static void state_write(const tickst* t) {
	char path[PATH_MAX + 16];
	dm_buf b = {0};
	dm_buf_printf(
		&b,
		"{\"pool\":\"%s\",\"signature\":\"%s\",\"epoch\":%llu,\"credit\":%.3f,\"seed_elapsed_s\":%."
		"1f,"
		"\"seed_evaluated\":%llu,\"weighting\":\"aes\"}\n",
		t->kind == T_ACCESS ? "access" : "mutation", t->sig, (unsigned long long) t->epoch,
		t->credit, t->seed_elapsed, (unsigned long long) t->seed_evaluated
	);
	snprintf(path, sizeof path, "%s/state.json", t->dir);
	dm_write_file(path, b.p, b.n, NULL);
	dm_buf_free(&b);
}

// #endregion

void dm_discovery_incumbent(dm_sample* s) {
	dm_codec_ctx c;
	memset(&c, 0, sizeof c);
	int z = dm_codec_cost(DM_P_ZSTD1, s->cur, &c);
	if (z < (int) s->best_cost) {
		s->best_cost = (uint16_t) z;
		s->best = DM_P_ZSTD1;
	}
}

// #region batches

static void hdr_fields(const uint8_t* h, uint32_t* snap, uint32_t* family, uint8_t* split) {
	memcpy(snap, h + offsetof(dm_sample, snap_id), 4);
	memcpy(family, h + offsetof(dm_sample, family), 4);
	*split = h[offsetof(dm_sample, split)];
}

typedef struct q4c {
	uint32_t idx, family;
} q4c;

static int cmp_q4c(const void* a, const void* b) {
	const q4c *x = a, *y = b;
	if (x->family != y->family) return x->family < y->family ? -1 : 1;
	return x->idx < y->idx ? -1 : x->idx > y->idx;
}

// the Q4 half of the residual train batch: every Q4 train sample is found by one pass over the
// headers, the quota per family is water-filled, and the samples of a family are drawn at random
static int q4_take(tickst* t, int fd, size_t n, size_t target, dm_rng* r, uint8_t* taken) {
	size_t cap = 1024, nc = 0;
	q4c* c = malloc(cap * sizeof *c);
	if (!c) return DM_ENOMEM;
	for (size_t i = 0; i < n; i++) {
		uint8_t h[32], split;
		uint32_t snap, fam;
		if ((i & 4095) == 0 && dm_stop_flag) break;
		if (pread(fd, h, sizeof h, (off_t) (i * sizeof(dm_sample))) != (ssize_t) sizeof h) continue;
		hdr_fields(h, &snap, &fam, &split);
		if (split != 0 || !dm_pool_q4_has(t->q4, t->nq4, snap)) continue;
		if (nc == cap) {
			q4c* nn = realloc(c, cap * 2 * sizeof *c);
			if (!nn) break;
			c = nn;
			cap *= 2;
		}
		c[nc++] = (q4c){(uint32_t) i, fam};
	}
	qsort(c, nc, sizeof *c, cmp_q4c);
	size_t nf = 0;
	for (size_t i = 0; i < nc; i++) nf += i == 0 || c[i].family != c[i - 1].family;
	uint32_t *cnt = calloc(nf ? nf : 1, sizeof *cnt), *quota = calloc(nf ? nf : 1, sizeof *quota);
	if (!cnt || !quota) {
		free(c), free(cnt), free(quota);
		return DM_ENOMEM;
	}
	size_t f = 0;
	for (size_t i = 0; i < nc; i++) {
		if (i && c[i].family != c[i - 1].family) f++;
		cnt[f]++;
	}
	dm_pool_waterfill(cnt, nf, (uint32_t) target, quota);
	f = 0;
	for (size_t a = 0; a < nc; f++) {
		size_t e = a;
		while (e < nc && c[e].family == c[a].family) e++;
		for (uint32_t k = 0; k < quota[f]; k++) {
			size_t j = a + k + dm_rng_below(r, (uint32_t) (e - a - k));
			q4c tmp = c[a + k];
			c[a + k] = c[j];
			c[j] = tmp;
			dm_sample* dst = &t->train[t->ntrain];
			if (pread(fd, dst, sizeof *dst, (off_t) ((size_t) c[a + k].idx * sizeof(dm_sample))) !=
				(ssize_t) sizeof *dst)
				continue;
			dm_discovery_incumbent(dst);
			taken[c[a + k].idx] = 1;
			t->ntrain++;
			t->ntrain_q4++;
		}
		a = e;
	}
	free(c), free(cnt), free(quota);
	return DM_OK;
}

// 0 loaded, 1 not enough samples yet, negative on error
static int tick_load(tickst* t, const char* pool, dm_error* err) {
	int fd = open(pool, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return errno == ENOENT ? 1 : dm_err_set(err, DM_EIO, "open %s: %s", pool, strerror(errno));
	off_t sz = lseek(fd, 0, SEEK_END);
	size_t n = sz > 0 ? (size_t) sz / sizeof(dm_sample) : 0;
	if (n < 128) {
		close(fd);
		return 1;
	}
	size_t TB = knobs.train_batch, VB = knobs.val_batch;
	t->train = calloc(TB, sizeof *t->train);
	t->val = calloc(VB, sizeof *t->val);
	if (!t->train || !t->val) {
		close(fd);
		return DM_ENOMEM;
	}
	if (t->nq4) t->val_q4 = calloc(VB, 1);
	dm_rng r;
	dm_rng_seed(&r, (uint64_t) time(NULL) ^ n);
	int whole = n <= TB + VB;
	uint8_t* taken = NULL;
	if (t->nq4 && !whole && t->kind == T_RESIDUAL) {
		taken = calloc(n, 1);
		if (!taken) {
			close(fd);
			return DM_ENOMEM;
		}
		int rc = q4_take(t, fd, n, TB / 2, &r, taken);
		if (rc) {
			free(taken);
			close(fd);
			return rc;
		}
	}
	double examined = 0, val_seen = 0;
	for (size_t tries = 0, i = 0; tries < (whole ? n : (TB + VB) * 6); tries++, i++) {
		if (t->ntrain == TB && t->nval == VB) break;
		size_t idx = whole ? i : (size_t) (dm_rng_next(&r) % n);
		if (taken && taken[idx]) continue;
		off_t off = (off_t) (idx * sizeof(dm_sample));
		uint8_t h[32], split;
		uint32_t snap, fam;
		// the frozen test split is never read: its header byte decides before the page is loaded
		if (pread(fd, h, sizeof h, off) != (ssize_t) sizeof h) continue;
		hdr_fields(h, &snap, &fam, &split);
		examined++;
		if (split == 1 && !dm_family_is_release(fam)) val_seen++;
		dm_sample* dst = NULL;
		if (split == 0 && t->ntrain < TB) {
			dst = &t->train[t->ntrain];
		}
		else if (split == 1 && t->nval < VB) {
			// like the frozen split, a release family is decided by its header and never loaded
			if (dm_family_is_release(fam)) continue;
			dst = &t->val[t->nval];
		}
		if (!dst) continue;
		if (pread(fd, dst, sizeof *dst, off) != (ssize_t) sizeof *dst) continue;
		dm_discovery_incumbent(dst);
		if (taken) taken[idx] = 1;
		if (split == 0) {
			t->ntrain++;
		}
		else {
			if (t->val_q4) t->val_q4[t->nval] = (uint8_t) dm_pool_q4_has(t->q4, t->nq4, snap);
			t->nval++;
		}
	}
	free(taken);
	close(fd);
	t->val_split_est = whole || examined <= 0 ? val_seen : (double) n * val_seen / examined;
	return t->ntrain >= 64 ? 0 : 1;
}

static int read_sample(int fd, size_t idx, dm_sample* dst) {
	if (pread(fd, dst, sizeof *dst, (off_t) (idx * sizeof(dm_sample))) != (ssize_t) sizeof *dst)
		return -1;
	dm_discovery_incumbent(dst);
	return 0;
}

// a draw of up to k items of one kind (split 0, promotion or release families) by weight
static size_t pool_draw_kind(const tickst* t, int kind, size_t k, uint64_t seed, uint32_t* out) {
	size_t n = t->info.n, m = 0;
	float* w = malloc((n ? n : 1) * sizeof *w);
	uint32_t* ix = malloc((n ? n : 1) * sizeof *ix);
	if (!w || !ix) {
		free(w), free(ix);
		return 0;
	}
	for (size_t i = 0; i < n; i++) {
		uint8_t sp = t->psplit[i];
		int rel = sp == 1 && dm_family_is_release(t->pfam[i]);
		int want = kind == 0 ? sp == 0 : kind == 1 ? sp == 1 && !rel : rel;
		if (!want) continue;
		w[m] = t->pw[i];
		ix[m++] = (uint32_t) i;
	}
	uint32_t* pick = malloc((k ? k : 1) * sizeof *pick);
	size_t got = pick ? dm_pool_draw(w, m, k, seed, pick) : 0;
	for (size_t i = 0; i < got; i++) out[i] = ix[pick[i]];
	free(w), free(ix), free(pick);
	return got;
}

// the pool's batches: a weighted draw of the train samples and of the promotion samples
static int pool_load(tickst* t, dm_error* err) {
	float* w = NULL;
	uint8_t* sp = NULL;
	uint32_t* fam = NULL;
	int rc = dm_pool_open(t->dir, &w, &sp, &fam, &t->info, err);
	if (rc) return rc;
	t->pw = w;
	t->psplit = sp;
	t->pfam = fam;
	if (t->info.n < 128 || t->info.train < 64) return 1;
	size_t TB = knobs.train_batch, VB = knobs.val_batch;
	t->train = calloc(TB, sizeof *t->train);
	t->val = calloc(VB, sizeof *t->val);
	t->wval = calloc(VB, sizeof *t->wval);
	uint32_t *ti = malloc(TB * sizeof *ti), *vi = malloc(VB * sizeof *vi);
	if (!t->train || !t->val || !t->wval || !ti || !vi) {
		free(ti), free(vi);
		return DM_ENOMEM;
	}
	char pool[PATH_MAX + 16];
	snprintf(pool, sizeof pool, "%s/pool.bin", t->dir);
	int fd = open(pool, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		free(ti), free(vi);
		return dm_err_set(err, DM_EIO, "open %s: %s", pool, strerror(errno));
	}
	uint64_t seed = (uint64_t) time(NULL) ^ t->info.n;
	size_t nt = pool_draw_kind(t, 0, TB, seed, ti), nv = pool_draw_kind(t, 1, VB, seed + 1, vi);
	for (size_t i = 0; i < nt; i++)
		if (!read_sample(fd, ti[i], &t->train[t->ntrain])) t->ntrain++;
	for (size_t i = 0; i < nv; i++) {
		if (read_sample(fd, vi[i], &t->val[t->nval])) continue;
		t->wval[t->nval++] = t->pw[vi[i]];
	}
	close(fd);
	free(ti), free(vi);
	t->val_split_est = (double) t->info.promo;
	return t->ntrain >= 64 ? 0 : 1;
}

// the release batch of a pool, read once when a program first needs it
static void pool_load_release(tickst* t) {
	if (t->rel || !t->psplit) return;
	size_t VB = knobs.val_batch;
	t->rel = calloc(VB, sizeof *t->rel);
	t->wrel = calloc(VB, sizeof *t->wrel);
	uint32_t* ri = malloc(VB * sizeof *ri);
	char pool[PATH_MAX + 16];
	snprintf(pool, sizeof pool, "%s/pool.bin", t->dir);
	int fd = open(pool, O_RDONLY | O_CLOEXEC);
	if (!t->rel || !t->wrel || !ri || fd < 0) {
		if (fd >= 0) close(fd);
		free(ri);
		return;
	}
	size_t k = pool_draw_kind(t, 2, VB, 7, ri);
	for (size_t i = 0; i < k; i++) {
		if (read_sample(fd, ri[i], &t->rel[t->nrel])) continue;
		t->wrel[t->nrel++] = t->pw[ri[i]];
	}
	close(fd);
	free(ri);
}

// #endregion

// #region seeding

// the pool starts from the residual population: a read-only copy of its checkpoint with the
// enumeration marked unfinished (the e_done word, offset 72), so the pool enumerates on its own
// batch
#define CKPT_EDONE_OFF 72
#define CKPT_EVAL_OFF 32
#define CKPT_ELAPSED_OFF 80

int dm_search_seed_ckpt(
	const char* from, const char* to, double* elapsed, uint64_t* evaluated, dm_error* err
) {
	dm_buf b = {0};
	if (elapsed) *elapsed = 0;
	if (evaluated) *evaluated = 0;
	if (dm_read_file(from, &b, 64u << 20, NULL)) return 0;
	if (b.n < CKPT_ELAPSED_OFF + 8 || memcmp(b.p, "DMSRCH01", 8)) {
		dm_buf_free(&b);
		return 0;
	}
	if (elapsed) memcpy(elapsed, b.p + CKPT_ELAPSED_OFF, 8);
	if (evaluated) memcpy(evaluated, b.p + CKPT_EVAL_OFF, 8);
	uint64_t zero = 0;
	memcpy(b.p + CKPT_EDONE_OFF, &zero, 8);
	int rc = dm_write_file(to, b.p, b.n, err);
	dm_buf_free(&b);
	return rc ? rc : 1;
}

// #endregion

static void tick_cfg(tickst* t, dm_search_cfg* c, int lab) {
	dm_search_cfg_defaults(c);
	c->seed = 1;
	c->nthreads = 2;
	c->use_gpu = 1;
	c->ckpt_every_s = knobs.ckpt_s;
	const char* cap = getenv("DM_GPU_MEM_CAP");
	if (cap && atoll(cap) > 0) c->gpu_mem_cap = (uint64_t) atoll(cap);
	if (lab) {
		c->probe = 64;
		c->promote_pages = 30;
		c->promote_families = 3;
	}
	if (knobs.small) {
		c->probe = 32;
		c->prefilter = 12;
		c->enum_max = 3;
		c->beam = 128;
		c->children = 128;
		c->lag_start = 4;
		c->lag_max = 8;
		c->widths = 1 | 4;
	}
	(void) t;
}

static int tick_setup(tickst* t, const char* root, int lab, dm_error* err) {
	char pool[PATH_MAX], dir[PATH_MAX];
	snprintf(pool, sizeof pool, "%s/keep/%s", root, lab ? "lab/pool.bin" : "samples/pool.bin");
	snprintf(dir, sizeof dir, "%s/keep/discovery%s", root, lab ? "/lab" : "");
	t->kind = lab ? T_LAB : T_RESIDUAL;
	if (!lab) dm_pool_q4_load(root, &t->q4, &t->nq4);
	int rc = tick_load(t, pool, err);
	if (rc) {
		tick_free_load(t);
		return rc;
	}
	if ((rc = dm_mkdir_p(dir, err))) return rc;
	char lp[PATH_MAX + 16];
	snprintf(lp, sizeof lp, "%s/last.json", dir);
	FILE* lf = fopen(lp, "r");
	if (lf) {
		char b[4096];
		size_t n = fread(b, 1, sizeof b - 1, lf);
		b[n] = 0;
		fclose(lf);
		const char* q = strstr(b, "\"epoch\":");
		if (q) t->epoch = strtoull(q + 8, NULL, 10);
	}
	dm_search_cfg c;
	tick_cfg(t, &c, lab);
	if (snprintf(c.ckpt_path, sizeof c.ckpt_path, "%s/ckpt.bin", dir) >= (int) sizeof c.ckpt_path)
		return dm_err_set(err, DM_EINVAL, "discovery: root path too long");
	dm_search_order_probe(t->train, t->ntrain, c.probe, c.seed);
	t->s = dm_search_new(&c, t->train, t->ntrain);
	if (!t->s) return DM_ENOMEM;
	dm_error e;
	int rr = dm_search_resume(t->s, &e);
	if (rr < 0) dm_log(DM_LOG_WARN, "discovery: checkpoint ignored (%s)", e.msg);
	dm_log(
		DM_LOG_INFO, "discovery%s: %zu train (%zu from Q4), %zu validation samples, %s%s",
		lab ? " lab" : "", t->ntrain, t->ntrain_q4, t->nval,
		dm_search_gpu_active(t->s) ? "gpu" : "cpu", rr > 0 ? ", resumed" : ""
	);
	snprintf(t->root, sizeof t->root, "%s", root);
	snprintf(t->dir, sizeof t->dir, "%s", dir);
	t->lab = lab;
	t->live = 1;
	t->last_promote = now_s();
	if (knobs.promote_s > 0)
		t->epoch_at = (floor(dm_search_elapsed(t->s) / knobs.promote_s) + 1) * knobs.promote_s;
	return DM_OK;
}

static int pool_setup(tickst* t, const char* root, int kind, dm_error* err) {
	t->kind = kind;
	snprintf(
		t->dir, sizeof t->dir, "%s/keep/discovery/%s", root,
		kind == T_ACCESS ? "access" : "mutation"
	);
	int rc = pool_load(t, err);
	if (rc) {
		tick_free_load(t);
		return rc;
	}
	snprintf(t->sig, sizeof t->sig, "%s", t->info.signature);
	char sp[PATH_MAX + 16], ck[PATH_MAX + 16], rck[PATH_MAX];
	snprintf(sp, sizeof sp, "%s/state.json", t->dir);
	snprintf(ck, sizeof ck, "%s/ckpt.bin", t->dir);
	snprintf(rck, sizeof rck, "%s/keep/discovery/ckpt.bin", root);
	dm_buf sb = {0};
	char saved_sig[65] = "";
	if (!dm_read_file(sp, &sb, 1u << 16, NULL)) {
		dm_buf_put(&sb, "", 1);
		const char* q = strstr((const char*) sb.p, "\"signature\":\"");
		if (q && sscanf(q + 13, "%64[0-9a-f]", saved_sig) != 1) saved_sig[0] = 0;
		t->epoch = json_u64((const char*) sb.p, "\"epoch\":");
		t->credit = json_dbl((const char*) sb.p, "\"credit\":");
		t->seed_elapsed = json_dbl((const char*) sb.p, "\"seed_elapsed_s\":");
		t->seed_evaluated = json_u64((const char*) sb.p, "\"seed_evaluated\":");
	}
	dm_buf_free(&sb);
	int same = t->sig[0] && !strcmp(saved_sig, t->sig) && access(ck, F_OK) == 0;
	if (!same && (rc = dm_mkdir_p(t->dir, err))) return rc;
	int resumable = same;
	dm_search_cfg c;
	tick_cfg(t, &c, 0);
	c.seed = kind == T_ACCESS ? 2 : 3;
	if (!knobs.small) c.enum_max = 4;
	snprintf(c.ckpt_path, sizeof c.ckpt_path, "%s", ck);
	if (!same) {
		double el = 0;
		uint64_t ev = 0;
		int sr = dm_search_seed_ckpt(rck, ck, &el, &ev, err);
		if (sr < 0) return sr;
		resumable = sr == 1;
		// a checkpoint of another pool build must not be resumed on this objective
		if (!resumable) unlink(ck);
		t->seed_elapsed = el;
		t->seed_evaluated = ev;
		t->credit = 0;
		dm_log(
			DM_LOG_INFO, "discovery %s: %s", kind == T_ACCESS ? "access" : "mutation",
			sr ? "seeded from the residual checkpoint" : "no residual checkpoint, starting empty"
		);
	}
	dm_search_order_probe(t->train, t->ntrain, c.probe, c.seed);
	t->s = dm_search_new(&c, t->train, t->ntrain);
	if (!t->s) return DM_ENOMEM;
	dm_error e;
	int rr = resumable ? dm_search_resume(t->s, &e) : 0;
	if (rr < 0) dm_log(DM_LOG_WARN, "discovery: checkpoint ignored (%s)", e.msg);
	dm_log(
		DM_LOG_INFO, "discovery %s: %zu train, %zu promotion samples (%u promotion families), %s%s",
		kind == T_ACCESS ? "access" : "mutation", t->ntrain, t->nval, t->info.promo_families,
		dm_search_gpu_active(t->s) ? "gpu" : "cpu", rr > 0 ? ", resumed" : ""
	);
	snprintf(t->root, sizeof t->root, "%s", root);
	t->live = 1;
	double own = dm_search_elapsed(t->s) - t->seed_elapsed;
	if (own < 0) own = 0;
	if (knobs.promote_s > 0) t->epoch_at = (floor(own / knobs.promote_s) + 1) * knobs.promote_s;
	state_write(t);
	return DM_OK;
}

int dm_discovery_suspend(dm_error* err) {
	int first = DM_OK;
	static const int order[] = {T_RESIDUAL, T_ACCESS, T_MUTATION};
	for (size_t i = 0; i < sizeof order / sizeof order[0]; i++) {
		tickst* t = &TS[order[i]];
		if (!t->live) continue;
		dm_error e = {0};
		int rc = dm_search_save(t->s, t->s->cfg.ckpt_path, &e);
		if (t->kind != T_RESIDUAL) state_write(t);
		tick_reset(t);
		if (rc && first == DM_OK) {
			first = rc;
			if (err) *err = e;
		}
	}
	return first;
}

// #region epochs

static void epoch_head(
	dm_buf* b, const tickst* t, size_t nent, double elapsed_s, uint64_t evaluated
) {
	const dm_frontier_pt* fr;
	size_t nf = dm_search_frontier(t->s, &fr);
	dm_buf_printf(
		b,
		"{\"epoch\":%llu,\"evaluated\":%llu,\"page_evals\":%llu,\"last_improvement_at\":%lld,"
		"\"elapsed_s\":%.0f,\"gpu\":%d,\"population\":%zu,\"promoted\":%zu,\"enum_done\":%d,"
		"\"val_promotion\":%zu,\"frontier\":[",
		(unsigned long long) t->epoch, (unsigned long long) evaluated,
		(unsigned long long) dm_search_page_evals(t->s),
		(long long) dm_search_last_improvement(t->s), elapsed_s, dm_search_gpu_active(t->s),
		(size_t) t->s->npop, nent, dm_search_enum_done(t->s), t->nval
	);
	for (size_t i = 0; i < nf && i < 64; i++) {
		char txt[256];
		if (dm_dsl_print(&fr[i].d, txt, sizeof txt)) continue;
		dm_buf_printf(
			b, "%s{\"program\":\"%s\",\"gain\":%lld,\"nops\":%u,\"decode_ns\":%.0f}", i ? "," : "",
			txt, (long long) fr[i].gain, fr[i].nops, fr[i].decode_ns
		);
	}
	dm_buf_printf(b, "]");
}

static void epoch_write(const tickst* t, const dm_buf* b, const char* dir) {
	char path[PATH_MAX + 32];
	snprintf(path, sizeof path, "%s/epoch-%04llu.json", dir, (unsigned long long) t->epoch);
	dm_write_file(path, b->p, b->n, NULL);
	snprintf(path, sizeof path, "%s/last.json", dir);
	dm_write_file(path, b->p, b->n, NULL);
}

// bytes the program saves on the Q4 samples of the promotion batch
static void val_q4_stratum(tickst* t, dm_buf* b) {
	size_t nq = 0;
	if (!t->val_q4) return;
	for (size_t i = 0; i < t->nval; i++) nq += t->val_q4[i];
	dm_buf_printf(b, ",\"val_q4\":{\"samples\":%zu", nq);
	if (nq && t->s->npromo) {
		dm_sample* sub = malloc(nq * sizeof *sub);
		uint32_t* bits = malloc(nq * sizeof *bits);
		if (sub && bits) {
			size_t k = 0;
			for (size_t i = 0; i < t->nval; i++)
				if (t->val_q4[i]) sub[k++] = t->val[i];
			dm_dsl d = t->s->promo[0].d;
			dm_screen_cpu(t->s->cfg.cpu_path, t->s->cfg.nthreads, &d, 1, sub, nq, bits);
			dm_gain g;
			dm_gain_of(bits, sub, nq, &g);
			uint8_t eb[64];
			size_t st = 0, th = 0;
			dm_dsl_encode(&d, eb, sizeof eb, &st, &th);
			char txt[256];
			if (dm_dsl_print(&d, txt, sizeof txt)) snprintf(txt, sizeof txt, "?");
			dm_buf_printf(
				b, ",\"program\":\"%s\",\"net\":%lld,\"wins\":%u,\"families\":%u", txt,
				(long long) (g.saved - (int64_t) (st + th)), g.wins, g.families
			);
		}
		free(sub);
		free(bits);
	}
	dm_buf_printf(b, "}");
}

static void tick_epoch(
	tickst* t, const dm_catalog_entry* ent, size_t nent, const char* dir, int turn
) {
	dm_buf b = {0};
	epoch_head(&b, t, nent, dm_search_elapsed(t->s), dm_search_evaluated(t->s));
	// why nothing (or what) was promoted: the thresholds this epoch and the best candidates checked
	dm_buf_printf(
		&b,
		",\"promotion_check\":{\"need_pages\":%u,\"need_families\":%d,\"val_batch\":%zu,"
		"\"val_split_est\":%.0f,\"top\":[",
		t->s->need_pages, t->s->cfg.promote_families, t->nval, t->val_split_est
	);
	for (size_t i = 0; i < t->s->npromo; i++) {
		char txt[256];
		if (dm_dsl_print(&t->s->promo[i].d, txt, sizeof txt)) snprintf(txt, sizeof txt, "?");
		dm_buf_printf(
			&b, "%s{\"program\":\"%s\",\"net\":%lld,\"wins\":%u,\"families\":%u}", i ? "," : "",
			txt, (long long) t->s->promo[i].net, t->s->promo[i].wins, t->s->promo[i].families
		);
	}
	dm_buf_printf(&b, "]}");
	if (turn) {
		dm_buf_printf(
			&b,
			",\"pool\":\"residual\",\"weighting\":\"%s\",\"train_q4\":%zu,\"train\":%zu,\"share\":%"
			"d,"
			"\"credit\":%.1f,\"attach_ms\":%.1f",
			t->ntrain_q4 ? "q4-half" : "uniform", t->ntrain_q4, t->ntrain, knobs.share[0],
			t->credit, dm_search_attach_ms(t->s)
		);
	}
	val_q4_stratum(t, &b);
	dm_buf_printf(&b, "}\n");
	epoch_write(t, &b, dir);
	dm_buf_free(&b);
	(void) ent;
}

static void tick_promote(tickst* t, int turn) {
	char dir[PATH_MAX], cat[PATH_MAX];
	snprintf(dir, sizeof dir, "%s/keep/discovery%s", t->root, t->lab ? "/lab" : "");
	snprintf(cat, sizeof cat, "%s/keep/%s", t->root, t->lab ? "lab/catalog.json" : "catalog.json");
	dm_catalog_entry* ent = NULL;
	size_t n = 0;
	t->epoch++;
	t->s->promote_scale =
		t->val_split_est > (double) t->nval ? (double) t->nval / t->val_split_est : 1.0;
	if (dm_search_promote(t->s, t->val, t->nval, 64, &ent, &n) == DM_OK && n) {
		dm_error e;
		if (dm_catalog_write(cat, ent, n, t->epoch, &e))
			dm_log(DM_LOG_WARN, "discovery: catalog write failed (%s)", e.msg);
	}
	tick_epoch(t, ent, n, dir, turn);
	free(ent);
	t->last_promote = now_s();
}

typedef struct pcand {
	size_t i;
	int64_t whole_net;
} pcand;

static int cmp_pcand(const void* a, const void* b) {
	const pcand *x = a, *y = b;
	if (x->whole_net != y->whole_net) return x->whole_net > y->whole_net ? -1 : 1;
	return x->i < y->i ? -1 : x->i > y->i;
}

static double fin(double v) {
	return isfinite(v) ? v : 0;
}

// the epoch of an access or mutation pool: restart-layout rules on the top programs; promotes
// nothing
static void pool_epoch(tickst* t) {
	int kind = t->kind == T_ACCESS ? DM_POOL_ACCESS : DM_POOL_MUTATION;
	const char* name = kind == DM_POOL_ACCESS ? "access" : "mutation";
	t->epoch++;
	size_t nc = t->s->npop < 64 ? t->s->npop : 64,
		   nv = t->nval < JUDGE_PAGES ? t->nval : JUDGE_PAGES;
	dm_buf b = {0}, cand = {0};
	dm_dsl* progs = malloc((nc ? nc : 1) * sizeof *progs);
	uint32_t* bits = malloc((nc * nv + 1) * sizeof *bits);
	pcand* pc = malloc((nc ? nc : 1) * sizeof *pc);
	double *wp = malloc((nc ? nc : 1) * sizeof *wp), *rp = malloc((nc ? nc : 1) * sizeof *rp);
	dm_pool_page* pg = malloc((nv ? nv : 1) * sizeof *pg);
	size_t nj = 0, npromotable = 0;
	double rank_corr = 0;
	int evaluable =
		(uint32_t) t->info.promo_families >=
		(uint32_t) (kind == DM_POOL_ACCESS ? DM_POOL_ACCESS_MIN_PROMO : DM_POOL_MIN_FAMILIES);
	char top_reason[64] = "";
	int top_failed = 0;
	dm_buf_printf(
		&cand, "{\"epoch\":%llu,\"pool\":\"%s\",\"promotable\":", (unsigned long long) t->epoch,
		name
	);
	if (progs && bits && pc && wp && rp && pg && nc && nv) {
		for (size_t i = 0; i < nc; i++) progs[i] = t->s->pop[i].d;
		int rc = dm_screen_cpu(t->s->cfg.cpu_path, t->s->cfg.nthreads, progs, nc, t->val, nv, bits);
		for (size_t i = 0; !rc && i < nc; i++) {
			dm_gain g;
			dm_gain_of(bits + i * nv, t->val, nv, &g);
			uint8_t eb[64];
			size_t st = 0, th = 0;
			dm_dsl_encode(&progs[i], eb, sizeof eb, &st, &th);
			pc[i] = (pcand){i, g.saved - (int64_t) (st + th)};
		}
		if (!rc) {
			// whole-page bytes against restart-layout bytes of the same programs on the first pages
			size_t ns = nv < 32 ? nv : 32;
			for (size_t i = 0; i < nc; i++) {
				double a = 0, r = 0;
				for (size_t j = 0; j < ns; j++) {
					uint32_t bt = bits[i * nv + j];
					dm_dsl_ctx c;
					dm_dsl_ctx_of(&t->val[j], &c);
					int rb = dm_pool_restart_bytes(&progs[i], &c, t->val[j].cur, DM_POOL_R);
					a += bt == UINT32_MAX ? 4100 : dm_dsl_bytes(bt);
					r += rb;
				}
				wp[i] = a;
				rp[i] = r;
			}
			rank_corr = fin(dm_pool_spearman(wp, rp, nc));
			qsort(pc, nc, sizeof *pc, cmp_pcand);
			dm_buf_printf(
				&cand, "%%PROMOTABLE%%,\"evaluable\":%d,\"n_promo_families\":%u,\"candidates\":[",
				evaluable, t->info.promo_families
			);
			double t_zstd = 0;
			if (kind == DM_POOL_ACCESS) dm_pool_zstd_ns(t->val, nv, &t_zstd);
			for (size_t q = 0; q < nc && nj < RESTART_EVAL && pc[q].whole_net > 0; q++, nj++) {
				const dm_dsl* p = &progs[pc[q].i];
				dm_pool_meas m;
				dm_pool_verdict v;
				uint8_t eb[64];
				size_t st = 0, th = 0;
				dm_dsl_encode(p, eb, sizeof eb, &st, &th);
				dm_pool_rules rules = {
					kind, st + th, t->info.promo_families,
					kind == DM_POOL_ACCESS ? DM_POOL_ACCESS_MIN_PROMO : DM_POOL_MIN_FAMILIES
				};
				if (kind == DM_POOL_ACCESS)
					dm_pool_eval_access(p, t->val, t->wval, nv, DM_POOL_R, t_zstd, pg, &m);
				else
					dm_pool_eval_mutation(p, t->val, t->wval, nv, DM_POOL_R, pg, &m);
				dm_pool_judge(pg, nv, &rules, &v);
				dm_pool_release rel = {0};
				if (v.net_bytes > 0 && nj < 3) {
					pool_load_release(t);
					if (t->nrel) {
						dm_pool_page* rg = malloc(t->nrel * sizeof *rg);
						dm_pool_meas rm;
						if (rg) {
							if (kind == DM_POOL_ACCESS)
								dm_pool_eval_access(
									p, t->rel, t->wrel, t->nrel, DM_POOL_R, t_zstd, rg, &rm
								);
							else
								dm_pool_eval_mutation(
									p, t->rel, t->wrel, t->nrel, DM_POOL_R, rg, &rm
								);
							dm_pool_judge_release(rg, t->nrel, &rules, &rel);
						}
						free(rg);
					}
				}
				if (!nj) {
					snprintf(top_reason, sizeof top_reason, "%s", v.reason);
					top_failed = v.failed_clause;
				}
				int ok = v.promotable && rel.evaluable && rel.holds;
				npromotable += ok;
				char txt[256];
				if (dm_dsl_print(p, txt, sizeof txt)) snprintf(txt, sizeof txt, "?");
				dm_buf_printf(
					&cand,
					"%s{\"program\":\"%s\",\"gain_train\":%lld,\"whole_page_net\":%lld,\"net_"
					"bytes\":%lld,"
					"\"incumbent_bytes\":%lld,\"won\":%u,\"won_families\":%u,\"ns_inc\":%.1f,\"ns_"
					"new\":%.1f,"
					"\"ns_saving\":%.4f,\"trip_fail\":%u,\"slower_pairs\":%u,\"failed_clause\":%d,"
					"\"reason\":\"%s\","
					"\"release\":{\"families\":%u,\"evaluated\":%u,\"holding\":%u,\"evaluable\":%d,"
					"\"holds\":%d}",
					nj ? "," : "", txt, (long long) t->s->pop[pc[q].i].gain,
					(long long) pc[q].whole_net, (long long) v.net_bytes,
					(long long) v.incumbent_bytes, v.won, v.won_families, fin(v.ns_inc),
					fin(v.ns_new), fin(v.ns_saving), v.trip_fail, v.slower_pairs, v.failed_clause,
					v.reason, rel.families, rel.evaluated, rel.holding, rel.evaluable, rel.holds
				);
				if (kind == DM_POOL_MUTATION)
					dm_buf_printf(
						&cand, ",\"amplification\":%.2f", fin(dm_pool_amplification(p, t->val, nv))
					);
				dm_buf_printf(&cand, "}");
			}
		}
	}
	else {
		dm_buf_printf(
			&cand, "%%PROMOTABLE%%,\"evaluable\":%d,\"n_promo_families\":%u,\"candidates\":[",
			evaluable, t->info.promo_families
		);
	}
	dm_buf_printf(&cand, "]}\n");
	// the promotable flag is known only after the loop; it fills the placeholder
	char* ph = strstr((char*) cand.p, "%PROMOTABLE%");
	dm_buf fin = {0};
	if (ph) {
		dm_buf_put(&fin, cand.p, (size_t) (ph - (char*) cand.p));
		dm_buf_printf(&fin, "%s", npromotable ? "true" : "false");
		dm_buf_put(&fin, ph + 12, cand.n - (size_t) (ph + 12 - (char*) cand.p));
	}
	char path[PATH_MAX + 32];
	snprintf(path, sizeof path, "%s/candidates.json", t->dir);
	if (fin.n) dm_write_file(path, fin.p, fin.n, NULL);
	epoch_head(
		&b, t, 0, dm_search_elapsed(t->s) - t->seed_elapsed,
		dm_search_evaluated(t->s) - t->seed_evaluated
	);
	dm_buf_printf(
		&b,
		",\"pool\":\"%s\",\"weighting\":\"aes\",\"share\":%d,\"credit\":%.1f,\"n_promo_families\":%"
		"u,"
		"\"rank_corr\":%.3f,\"attach_ms\":%.1f,\"promotable\":%d,\"failed_clause\":%d,\"reason\":"
		"\"%s\","
		"\"checked\":%zu,\"train\":%zu,\"seed_elapsed_s\":%.0f,\"enum\":{\"e_done\":%d}}\n",
		name, knobs.share[kind == DM_POOL_ACCESS ? 1 : 2], t->credit, t->info.promo_families,
		rank_corr, dm_search_attach_ms(t->s), npromotable > 0, top_failed, top_reason, nj,
		t->ntrain, t->seed_elapsed, dm_search_enum_done(t->s)
	);
	epoch_write(t, &b, t->dir);
	state_write(t);
	dm_buf_free(&b);
	dm_buf_free(&cand);
	dm_buf_free(&fin);
	free(progs), free(bits), free(pc), free(wp), free(rp), free(pg);
}

// #endregion

int dm_discovery_tick(const char* root, int lab, dm_error* err) {
	if (!root || !*root) return dm_err_set(err, DM_EINVAL, "discovery: no root");
	tickst* t = &TS[lab != 0];
	if (t->live && strcmp(t->root, root)) tick_reset(t);
	if (!t->live) {
		int rc = tick_setup(t, root, lab != 0, err);
		if (rc == 1) {
			struct timespec ts = {
				(time_t) knobs.idle_s, (long) ((knobs.idle_s - (time_t) knobs.idle_s) * 1e9)
			};
			nanosleep(&ts, NULL);
			return DM_OK;
		}
		if (rc < 0) {
			tick_reset(t);
			return rc;
		}
	}
	int rc = dm_search_step(t->s, knobs.step_s);
	if (now_s() - t->last_promote >= knobs.promote_s) tick_promote(t, 0);
	return rc;
}

// #region turns

// the pool with the most credit among the eligible ones; ties go to the lowest index, -1 for none
int dm_turn_pick(const double* credit, const int* eligible, size_t n) {
	int best = -1;
	for (size_t i = 0; i < n; i++) {
		if (eligible[i] && (best < 0 || credit[i] > credit[best])) best = (int) i;
	}
	return best;
}

// every eligible pool earns its share of dt, the chosen one pays dt
void dm_turn_account(
	double* credit, const int* share, const int* eligible, size_t n, int chosen, double dt
) {
	double sum = 0;
	for (size_t i = 0; i < n; i++) sum += eligible[i] ? share[i] : 0;
	size_t ne = 0;
	for (size_t i = 0; i < n; i++) ne += eligible[i] != 0;
	for (size_t i = 0; i < n; i++) {
		if (!eligible[i]) continue;
		credit[i] += sum > 0 ? (double) share[i] / sum * dt : dt / (double) ne;
	}
	if (chosen >= 0) credit[chosen] -= dt;
}

static void turn_idle(void) {
	struct timespec ts = {
		(time_t) knobs.idle_s, (long) ((knobs.idle_s - (time_t) knobs.idle_s) * 1e9)
	};
	nanosleep(&ts, NULL);
}

int dm_discovery_turn(const char* root, dm_error* err) {
	if (!root || !*root) return dm_err_set(err, DM_EINVAL, "discovery: no root");
	static const int slot[NPOOLS] = {T_RESIDUAL, T_ACCESS, T_MUTATION};
	for (int i = 0; i < NPOOLS; i++) {
		tickst* t = &TS[slot[i]];
		if (t->live && strcmp(t->root, root)) tick_reset(t);
	}
	int eligible[NPOOLS] = {0};
	for (int i = 0; i < NPOOLS; i++) {
		tickst* t = &TS[slot[i]];
		if (!knobs.share[i]) continue;
		if (!t->live && now_s() >= t->retry_at) {
			int rc = i == 0 ? tick_setup(t, root, 0, err) : pool_setup(t, root, slot[i], err);
			if (rc < 0) {
				dm_log(
					DM_LOG_WARN, "discovery: %s pool not started: %s",
					i == 0   ? "residual"
					: i == 1 ? "access"
							 : "mutation",
					err ? err->msg : "error"
				);
				tick_reset(t);
				if (i == 0) return rc;
				t->retry_at = now_s() + POOL_RETRY_S;
			}
			else if (rc == 1) {
				tick_reset(t);
				t->retry_at = now_s() + (i == 0 ? knobs.idle_s : POOL_RETRY_S);
			}
		}
		eligible[i] = t->live;
	}
	double credit[NPOOLS];
	for (int i = 0; i < NPOOLS; i++) credit[i] = TS[slot[i]].credit;
	int pick = dm_turn_pick(credit, eligible, NPOOLS);
	if (pick < 0) {
		turn_idle();
		return DM_OK;
	}
	tickst* t = &TS[slot[pick]];
	double t0 = now_s();
	int rc = dm_search_step(t->s, knobs.step_s);
	double dt = now_s() - t0;
	t->own_s += dt;
	t->turns++;
	dm_turn_account(credit, knobs.share, eligible, NPOOLS, pick, dt);
	for (int i = 0; i < NPOOLS; i++) TS[slot[i]].credit = credit[i];
	double own = dm_search_elapsed(t->s) - t->seed_elapsed;
	if (own >= t->epoch_at) {
		if (pick == 0)
			tick_promote(t, 1);
		else
			pool_epoch(t);
		t->epoch_at =
			knobs.promote_s > 0 ? (floor(own / knobs.promote_s) + 1) * knobs.promote_s : 0;
	}
	return rc;
}

// #endregion

// #endregion

// #region release check

static int read_all(const char* path, char** out, size_t* n) {
	FILE* f = fopen(path, "rb");
	if (!f) return -1;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz < 0 || sz > (16 << 20)) {
		fclose(f);
		return -1;
	}
	char* b = malloc((size_t) sz + 1);
	if (!b || fread(b, 1, (size_t) sz, f) != (size_t) sz) {
		free(b);
		fclose(f);
		return -1;
	}
	fclose(f);
	b[sz] = 0;
	*out = b;
	*n = (size_t) sz;
	return 0;
}

int dm_discovery_release_check(const char* root, int lab, dm_error* err) {
	if (!root || !*root) return dm_err_set(err, DM_EINVAL, "discovery: no root");
	char pool[PATH_MAX], cat[PATH_MAX], dir[PATH_MAX], path[PATH_MAX + 32];
	snprintf(pool, sizeof pool, "%s/keep/%s", root, lab ? "lab/pool.bin" : "samples/pool.bin");
	snprintf(cat, sizeof cat, "%s/keep/%s", root, lab ? "lab/catalog.json" : "catalog.json");
	snprintf(dir, sizeof dir, "%s/keep/discovery%s", root, lab ? "/lab" : "");
	char* js = NULL;
	size_t jn = 0;
	if (read_all(cat, &js, &jn)) return DM_OK;
	int fd = open(pool, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		free(js);
		return DM_OK;
	}
	off_t sz = lseek(fd, 0, SEEK_END);
	size_t n = sz > 0 ? (size_t) sz / sizeof(dm_sample) : 0;
	dm_sample* rel = calloc(knobs.val_batch, sizeof *rel);
	size_t nrel = 0;
	for (size_t i = 0; rel && i < n && nrel < knobs.val_batch; i++) {
		off_t off = (off_t) (i * sizeof(dm_sample));
		uint8_t split;
		uint32_t fam;
		if (pread(fd, &split, 1, off + (off_t) offsetof(dm_sample, split)) != 1 || split != 1)
			continue;
		if (pread(fd, &fam, sizeof fam, off + (off_t) offsetof(dm_sample, family)) != sizeof fam)
			continue;
		if (!dm_family_is_release(fam)) continue;
		if (pread(fd, &rel[nrel], sizeof *rel, off) == (ssize_t) sizeof *rel)
			dm_discovery_incumbent(&rel[nrel++]);
	}
	close(fd);
	int rc = DM_OK;
	uint32_t* q4 = NULL;
	size_t nq4 = 0;
	if (!lab) dm_pool_q4_load(root, &q4, &nq4);
	if (rel && nrel) {
		uint64_t epoch = 0;
		snprintf(path, sizeof path, "%s/last.json", dir);
		char* lj = NULL;
		size_t ln = 0;
		if (!read_all(path, &lj, &ln)) {
			const char* q = strstr(lj, "\"epoch\":");
			if (q) epoch = strtoull(q + 8, NULL, 10);
			free(lj);
		}
		dm_buf b = {0};
		size_t nrq = 0;
		for (size_t i = 0; i < nrel; i++) nrq += (size_t) dm_pool_q4_has(q4, nq4, rel[i].snap_id);
		dm_buf_printf(
			&b,
			"{\"schema\":%d,\"epoch\":%llu,\"release_samples\":%zu,\"release_q4_samples\":%zu,"
			"\"programs\":[",
			DM_SCHEMA, (unsigned long long) epoch, nrel, nrq
		);
		int first = 1;
		for (const char* p = js; (p = strstr(p, "\"program\":\""));) {
			p += 11;
			const char* e = strchr(p, '"');
			char text[256];
			if (!e || (size_t) (e - p) >= sizeof text) break;
			memcpy(text, p, (size_t) (e - p));
			text[e - p] = 0;
			p = e;
			const char* gv = strstr(p, "\"gain_val\":");
			dm_dsl d;
			if (dm_dsl_parse(text, &d, NULL)) continue;
			uint32_t* bits = malloc(nrel * sizeof *bits);
			if (!bits) {
				rc = DM_ENOMEM;
				break;
			}
			dm_screen_cpu(DM_PATH_AUTO, 2, &d, 1, rel, nrel, bits);
			dm_gain g;
			dm_gain_of(bits, rel, nrel, &g);
			// the Q4 stratum of the release batch, reported beside the gate and never part of it
			long long q4saved = 0;
			uint32_t q4wins = 0;
			for (size_t i = 0; nq4 && i < nrel; i++) {
				if (!dm_pool_q4_has(q4, nq4, rel[i].snap_id) || bits[i] == UINT32_MAX) continue;
				int cost = dm_dsl_bytes(bits[i]);
				if (cost < (int) rel[i].best_cost) {
					q4saved += (int) rel[i].best_cost - cost;
					q4wins++;
				}
			}
			free(bits);
			uint8_t eb[64];
			size_t st = 0, th = 0;
			dm_dsl_encode(&d, eb, sizeof eb, &st, &th);
			long long net = (long long) g.saved - (long long) (st + th);
			dm_buf_printf(
				&b,
				"%s{\"program\":\"%s\",\"gain_promotion\":%lld,\"gain_release\":%lld,"
				"\"wins_release\":%u,\"families_release\":%u,\"holds\":%d,\"gain_release_q4\":%lld,"
				"\"wins_release_q4\":%u}",
				first ? "" : ",", text, gv ? strtoll(gv + 11, NULL, 10) : 0LL, net, g.wins,
				g.families, net > 0, q4saved - (long long) (st + th), q4wins
			);
			first = 0;
		}
		dm_buf_printf(&b, "]}\n");
		if (!rc) {
			snprintf(path, sizeof path, "%s/release-%04llu.json", dir, (unsigned long long) epoch);
			if (!(rc = dm_mkdir_p(dir, err))) rc = dm_write_file(path, b.p, b.n, err);
		}
		dm_buf_free(&b);
	}
	free(rel);
	free(js);
	free(q4);
	return rc;
}

// #endregion
