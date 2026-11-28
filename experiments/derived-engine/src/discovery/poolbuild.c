#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "instr.h"
#include "log.h"
#include "pools.h"
#include "safeio.h"
#include "stage.h"
#include "util.h"

// #region pool files

int dm_pool_q4_has(const uint32_t* ids, size_t n, uint32_t snap) {
	size_t lo = 0, hi = n;
	while (lo < hi) {
		size_t mid = (lo + hi) / 2;
		if (ids[mid] < snap)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo < n && ids[lo] == snap;
}

int dm_pool_q4_load(const char* root, uint32_t** ids, size_t* n) {
	char path[PATH_MAX];
	snprintf(path, sizeof path, "%s/keep/discovery/q4.u32", root);
	dm_buf b = {0};
	*ids = NULL;
	*n = 0;
	if (dm_read_file(path, &b, 64u << 20, NULL)) return 0;
	uint32_t cnt = 0;
	int ok = b.n >= 12 && !memcmp(b.p, "DMQ4SN01", 8);
	if (ok) memcpy(&cnt, b.p + 8, 4);
	ok = ok && b.n == 12 + (size_t) cnt * 4 && cnt > 0;
	if (ok) {
		*ids = malloc((size_t) cnt * 4);
		ok = *ids != NULL;
		if (ok) memcpy(*ids, b.p + 12, (size_t) cnt * 4);
		if (ok) *n = cnt;
	}
	dm_buf_free(&b);
	return ok ? 1 : 0;
}

int dm_pool_q4_write(const char* root, const uint32_t* ids, size_t n, dm_error* err) {
	char dir[PATH_MAX], path[PATH_MAX + 16];
	snprintf(dir, sizeof dir, "%s/keep/discovery", root);
	snprintf(path, sizeof path, "%s/q4.u32", dir);
	dm_buf b = {0};
	uint32_t cnt = (uint32_t) n;
	int rc = dm_buf_put(&b, "DMQ4SN01", 8);
	if (!rc) rc = dm_buf_put(&b, &cnt, 4);
	if (!rc && n) rc = dm_buf_put(&b, ids, n * 4);
	if (!rc) rc = dm_mkdir_p(dir, err);
	if (!rc) rc = dm_write_file(path, b.p, b.n, err);
	dm_buf_free(&b);
	return rc;
}

typedef struct q4acc {
	uint32_t* v;
	size_t n, cap;
} q4acc;

static int q4_cb(void* u, sqlite3_stmt* st) {
	q4acc* a = u;
	if (a->n == a->cap) {
		size_t nc = a->cap ? a->cap * 2 : 1024;
		uint32_t* nv = realloc(a->v, nc * sizeof *nv);
		if (!nv) return 1;
		a->v = nv;
		a->cap = nc;
	}
	a->v[a->n++] = (uint32_t) sqlite3_column_int64(st, 0);
	return 0;
}

long dm_pool_q4_refresh(struct dm_db* db, const char* root, dm_error* err) {
	q4acc a = {0};
	int rc = dm_db_each(
		db,
		"SELECT DISTINCT sn.id FROM snapshots sn JOIN workloads w ON w.run_dyn=sn.run_dyn WHERE"
		" sn.ladder=5 AND w.q=4 ORDER BY sn.id",
		"", q4_cb, &a
	);
	if (rc) {
		free(a.v);
		return dm_err_set(err, DM_EIO, "q4 list: database error");
	}
	rc = dm_pool_q4_write(root, a.v, a.n, err);
	long n = (long) a.n;
	free(a.v);
	return rc ? rc : n;
}

static int cmp_u32(const void* a, const void* b) {
	uint32_t x = *(const uint32_t*) a, y = *(const uint32_t*) b;
	return x < y ? -1 : x > y;
}

static uint32_t distinct(uint32_t* f, size_t n) {
	qsort(f, n, sizeof *f, cmp_u32);
	uint32_t d = 0;
	for (size_t i = 0; i < n; i++) d += i == 0 || f[i] != f[i - 1];
	return d;
}

int dm_pool_open(
	const char* dir, float** weights, uint8_t** split, uint32_t** family, dm_pool_info* in,
	dm_error* err
) {
	char pool[PATH_MAX], wp[PATH_MAX], jp[PATH_MAX];
	snprintf(pool, sizeof pool, "%s/pool.bin", dir);
	snprintf(wp, sizeof wp, "%s/weights.f32", dir);
	snprintf(jp, sizeof jp, "%s/pool.json", dir);
	memset(in, 0, sizeof *in);
	*weights = NULL;
	*split = NULL;
	*family = NULL;
	int fd = open(pool, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return errno == ENOENT ? 1 : dm_err_set(err, DM_EIO, "open %s: %s", pool, strerror(errno));
	off_t sz = lseek(fd, 0, SEEK_END);
	size_t n = sz > 0 ? (size_t) sz / sizeof(dm_sample) : 0;
	dm_buf wb = {0}, jb = {0};
	int rc = DM_OK;
	if (sz % (off_t) sizeof(dm_sample))
		rc = dm_err_set(err, DM_EINVAL, "%s: size is not whole samples", pool);
	if (!rc) rc = dm_read_file(wp, &wb, (size_t) -1 >> 2, err);
	if (!rc && wb.n != n * sizeof(float))
		rc = dm_err_set(err, DM_EINVAL, "%s: %zu bytes for %zu samples", wp, wb.n, n);
	if (!rc && dm_read_file(jp, &jb, 1u << 20, NULL))
		rc = dm_err_set(err, DM_EINVAL, "%s: missing", jp);
	if (rc) {
		close(fd);
		dm_buf_free(&wb);
		dm_buf_free(&jb);
		return rc;
	}
	*weights = malloc((n ? n : 1) * sizeof(float));
	*split = malloc(n ? n : 1);
	*family = malloc((n ? n : 1) * sizeof(uint32_t));
	uint32_t *ft = malloc((n ? n : 1) * 4), *fp = malloc((n ? n : 1) * 4),
			 *fr = malloc((n ? n : 1) * 4);
	if (!*weights || !*split || !*family || !ft || !fp || !fr) rc = DM_ENOMEM;
	size_t nt = 0, np = 0, nr = 0;
	for (size_t i = 0; !rc && i < n; i++) {
		uint8_t sp;
		uint32_t fam;
		off_t off = (off_t) (i * sizeof(dm_sample));
		if (pread(fd, &sp, 1, off + (off_t) offsetof(dm_sample, split)) != 1 ||
			pread(fd, &fam, 4, off + (off_t) offsetof(dm_sample, family)) != 4) {
			rc = dm_err_set(err, DM_EIO, "%s: short read", pool);
			break;
		}
		(*split)[i] = sp;
		(*family)[i] = fam;
		if (sp == 0)
			in->train++, ft[nt++] = fam;
		else if (sp == 1 && !dm_family_is_release(fam))
			in->promo++, fp[np++] = fam;
		else if (sp == 1)
			in->release++, fr[nr++] = fam;
		else
			in->test++;
	}
	close(fd);
	if (!rc) {
		memcpy(*weights, wb.p, n * sizeof(float));
		in->n = n;
		in->train_families = distinct(ft, nt);
		in->promo_families = distinct(fp, np);
		in->release_families = distinct(fr, nr);
		const char* q = strstr((const char*) jb.p, "\"signature\":\"");
		if (q) {
			q += 13;
			size_t k = 0;
			while (q[k] && q[k] != '"' && k < 64) k++;
			memcpy(in->signature, q, k);
			in->signature[k] = 0;
		}
	}
	free(ft), free(fp), free(fr);
	dm_buf_free(&wb);
	dm_buf_free(&jb);
	if (rc) {
		free(*weights), free(*split), free(*family);
		*weights = NULL, *split = NULL, *family = NULL;
	}
	return rc;
}

// #endregion

// #region builder core

typedef struct lite {
	uint32_t family, workload;
	float weight;
	uint8_t split, keep;
} lite;

struct dm_pool_build {
	int kind;
	char dir[PATH_MAX];
	size_t family_cap;
	FILE *stage, *ltf;
	char stage_path[PATH_MAX + 32], lt_path[PATH_MAX + 32];
	lite* lt;
	size_t n, cap;
	size_t sources;
};

// resume_n > 0 keeps the first resume_n staged samples from an interrupted build and appends after
// them
dm_pool_build* dm_pool_build_open(
	int kind, const char* dir, size_t family_cap, size_t resume_n, size_t resume_sources,
	dm_error* err
) {
	dm_pool_build* b = calloc(1, sizeof *b);
	if (!b) {
		dm_err_set(err, DM_ENOMEM, "pools: out of memory");
		return NULL;
	}
	b->kind = kind;
	b->family_cap = family_cap;
	snprintf(b->dir, sizeof b->dir, "%s", dir);
	snprintf(b->stage_path, sizeof b->stage_path, "%s/pool.stage.bin", dir);
	snprintf(b->lt_path, sizeof b->lt_path, "%s/pool.stage.lt", dir);
	const char* mode = resume_n ? "r+b" : "w+b";
	if (dm_mkdir_p(dir, err) || !(b->stage = fopen(b->stage_path, mode)) ||
		!(b->ltf = fopen(b->lt_path, mode))) {
		if (err && !err->code)
			dm_err_set(err, DM_EIO, "cannot open %s: %s", b->stage_path, strerror(errno));
		dm_pool_build_free(b);
		return NULL;
	}
	if (resume_n) {
		b->lt = malloc(resume_n * sizeof *b->lt);
		b->cap = resume_n;
		if (!b->lt || fread(b->lt, sizeof *b->lt, resume_n, b->ltf) != resume_n ||
			ftruncate(fileno(b->stage), (off_t) (resume_n * sizeof(dm_sample))) ||
			ftruncate(fileno(b->ltf), (off_t) (resume_n * sizeof *b->lt)) ||
			fseeko(b->stage, 0, SEEK_END) || fseeko(b->ltf, 0, SEEK_END)) {
			dm_err_set(
				err, DM_EIO, "pools: cannot resume %zu staged samples from %s", resume_n,
				b->stage_path
			);
			dm_pool_build_free(b);
			return NULL;
		}
		b->n = resume_n;
		b->sources = resume_sources;
	}
	return b;
}

dm_pool_build* dm_pool_build_new(int kind, const char* dir, size_t family_cap, dm_error* err) {
	return dm_pool_build_open(kind, dir, family_cap, 0, 0, err);
}

// flushes what is staged so a later build can resume from exactly n samples
int dm_pool_build_sync(dm_pool_build* b, size_t* n, size_t* sources) {
	if (fflush(b->stage) || fflush(b->ltf) || fsync(fileno(b->stage)) || fsync(fileno(b->ltf)))
		return DM_EIO;
	*n = b->n;
	*sources = b->sources;
	return DM_OK;
}

void dm_pool_build_free(dm_pool_build* b) {
	if (!b) return;
	if (b->stage) fclose(b->stage);
	if (b->ltf) fclose(b->ltf);
	free(b->lt);
	free(b);
}

size_t dm_pool_build_staged(const dm_pool_build* b) {
	return b->n;
}

static int stage_put(dm_pool_build* b, const dm_sample* x, uint32_t workload, float weight) {
	if (b->n == b->cap) {
		size_t nc = b->cap ? b->cap * 2 : 4096;
		lite* nl = realloc(b->lt, nc * sizeof *nl);
		if (!nl) return DM_ENOMEM;
		b->lt = nl;
		b->cap = nc;
	}
	if (fwrite(x, sizeof *x, 1, b->stage) != 1) return DM_EIO;
	b->lt[b->n] = (lite){x->family, workload, weight, x->split, 0};
	if (fwrite(&b->lt[b->n], sizeof *b->lt, 1, b->ltf) != 1) return DM_EIO;
	b->n++;
	return DM_OK;
}

typedef struct bctx {
	dm_pool_build* b;
	const dm_pool_snap* s;
	dm_row last;
	size_t row_i;
	uint8_t* hot;
	double total_reads;
	int rc;
} bctx;

static int b_row_put(dm_row_sink* rs, const dm_row* r) {
	bctx* c = rs->u;
	c->last = *r;
	c->row_i++;
	return 0;
}

static int b_sample_put(dm_sample_sink* ss, const dm_sample* x) {
	bctx* c = ss->u;
	const dm_pool_snap* s = c->s;
	if (c->last.page != x->page) return 0;
	dm_sample y = *x;
	float weight;
	if (c->b->kind == DM_POOL_ACCESS) {
		if (!c->hot || x->page >= s->nreads || !c->hot[x->page]) return 0;
		const dm_row* r = &c->last;
		int ra = r->cost[DM_P_ZERO];
		if (r->cost[DM_P_CONST] < ra) ra = r->cost[DM_P_CONST];
		if (r->cost[DM_P_MODULE] < ra) ra = r->cost[DM_P_MODULE];
		size_t ri = c->row_i - 1;
		if (s->m13 && ri < s->nm13 && s->m13[ri].page == x->page) {
			for (int k = 0; k < DM_DA_N; k++)
				if (s->m13[ri].cost[k] < ra) ra = s->m13[ri].cost[k];
		}
		int zc = r->cost[DM_P_ZSTD1], raw = r->cost[DM_P_RAW];
		int inc = zc < raw ? zc : raw;
		// a random-access form no dearer than the incumbent leaves nothing to win; the raw page
		// itself (cost DM_PAGE + 4) is native access and stays in
		if (ra < (int) DM_PAGE + 4 && ra <= inc) return 0;
		y.best_cost = (uint16_t) inc;
		y.best = zc < raw ? DM_P_ZSTD1 : DM_P_RAW;
		weight = (float) ((double) s->reads[x->page] / c->total_reads);
	}
	else {
		if (!s->rate || x->page >= s->nrate || !(s->rate[x->page] > 0) || !x->has_parent) return 0;
		if (c->last.changed < 1 || c->last.changed > 4096) return 0;
		weight = s->rate[x->page];
	}
	c->rc = stage_put(c->b, &y, s->workload, weight);
	return c->rc;
}

static int cmp_u64_desc(const void* a, const void* b) {
	uint64_t x = *(const uint64_t*) a, y = *(const uint64_t*) b;
	return x < y ? 1 : x > y ? -1 : 0;
}

int dm_pool_build_add(dm_pool_build* b, const dm_pool_snap* s, dm_error* err) {
	if (s->split == 2) return DM_OK;
	if (!s->cur) return dm_err_set(err, DM_EINVAL, "pools: no memory for snapshot %u", s->snap_id);
	bctx c = {.b = b, .s = s};
	uint32_t np = s->cur->npages;
	if (b->kind == DM_POOL_ACCESS) {
		size_t nr = s->nreads < np ? s->nreads : np;
		uint64_t* srt = malloc((nr ? nr : 1) * sizeof *srt);
		c.hot = calloc(np ? np : 1, 1);
		if (!srt || !c.hot) {
			free(srt);
			free(c.hot);
			return dm_err_set(err, DM_ENOMEM, "pools: out of memory");
		}
		size_t k = 0;
		long double tot = 0;
		for (size_t p = 0; p < nr; p++) {
			if (s->reads[p]) srt[k++] = s->reads[p];
			tot += s->reads[p];
		}
		qsort(srt, k, sizeof *srt, cmp_u64_desc);
		long double cum = 0, want = tot * (long double) (s->hot_frac > 0 ? s->hot_frac : 0.99);
		uint64_t thr = UINT64_MAX;
		for (size_t i = 0; i < k; i++) {
			cum += srt[i];
			thr = srt[i];
			if (cum >= want) break;
		}
		for (size_t p = 0; p < nr; p++) c.hot[p] = s->reads[p] && s->reads[p] >= thr;
		c.total_reads = (double) tot;
		free(srt);
		if (tot <= 0) {
			free(c.hot);
			return DM_OK;
		}
	}
	dm_row_sink rs = {b_row_put, &c};
	dm_sample_sink ss = {b_sample_put, &c};
	dm_price_cfg pc = {
		.bin_id = s->bin_id,
		.snap_id = s->snap_id,
		.family = s->family,
		.split = s->split,
		.sample_threshold = 0,
		.verify = 0,
		.time_decode_every = 0
	};
	dm_price_stats st;
	int rc = dm_price_snapshot(&pc, s->cur, s->parent, s->module_img, s->live, &rs, &ss, &st, err);
	free(c.hot);
	if (!rc) rc = c.rc;
	if (!rc) b->sources++;
	return rc;
}

void dm_pool_rates_add(uint16_t* chg, uint32_t npages, const dm_row* rows, size_t nrows) {
	for (size_t i = 0; i < nrows; i++) {
		if (rows[i].page < npages && rows[i].changed >= 1 && rows[i].changed <= 4096 &&
			chg[rows[i].page] < UINT16_MAX)
			chg[rows[i].page]++;
	}
}

typedef struct gk {
	uint32_t family, workload;
	float weight;
	size_t i;
} gk;

static int cmp_gk(const void* a, const void* b) {
	const gk *x = a, *y = b;
	if (x->family != y->family) return x->family < y->family ? -1 : 1;
	if (x->workload != y->workload) return x->workload < y->workload ? -1 : 1;
	if (x->weight != y->weight) return x->weight > y->weight ? -1 : 1;
	return x->i < y->i ? -1 : x->i > y->i;
}

// keeps the hottest pages of each workload up to the family cap, water-filled over its workloads
static int select_pages(dm_pool_build* b) {
	gk* g = malloc((b->n ? b->n : 1) * sizeof *g);
	if (!g) return DM_ENOMEM;
	for (size_t i = 0; i < b->n; i++)
		g[i] = (gk){b->lt[i].family, b->lt[i].workload, b->lt[i].weight, i};
	qsort(g, b->n, sizeof *g, cmp_gk);
	for (size_t a = 0; a < b->n;) {
		size_t e = a;
		while (e < b->n && g[e].family == g[a].family) e++;
		size_t nw = 0;
		for (size_t i = a; i < e; i++) nw += i == a || g[i].workload != g[i - 1].workload;
		uint32_t *cnt = calloc(nw, sizeof *cnt), *quota = calloc(nw, sizeof *quota);
		if (!cnt || !quota) {
			free(cnt);
			free(quota);
			free(g);
			return DM_ENOMEM;
		}
		size_t w = 0;
		for (size_t i = a; i < e; i++) {
			if (i > a && g[i].workload != g[i - 1].workload) w++;
			cnt[w]++;
		}
		dm_pool_waterfill(cnt, nw, (uint32_t) b->family_cap, quota);
		w = 0;
		uint32_t seen = 0;
		for (size_t i = a; i < e; i++) {
			if (i > a && g[i].workload != g[i - 1].workload) w++, seen = 0;
			if (seen++ < quota[w]) b->lt[g[i].i].keep = 1;
		}
		free(cnt);
		free(quota);
		a = e;
	}
	free(g);
	return DM_OK;
}

typedef struct wsum {
	uint32_t workload;
	double sum;
} wsum;

static int cmp_wsum(const void* a, const void* b) {
	uint32_t x = ((const wsum*) a)->workload, y = ((const wsum*) b)->workload;
	return x < y ? -1 : x > y;
}

int dm_pool_build_finish(dm_pool_build* b, size_t* kept, dm_error* err) {
	char pool[PATH_MAX + 40], wp[PATH_MAX + 40], jp[PATH_MAX + 40], fp[PATH_MAX + 40];
	snprintf(pool, sizeof pool, "%s/pool.bin", b->dir);
	snprintf(wp, sizeof wp, "%s/weights.f32", b->dir);
	snprintf(jp, sizeof jp, "%s/pool.json", b->dir);
	snprintf(fp, sizeof fp, "%s/pool.fmt", b->dir);
	int rc = select_pages(b);
	if (rc) return dm_err_set(err, rc, "pools: out of memory");
	wsum* ws = calloc(b->n ? b->n : 1, sizeof *ws);
	if (!ws) return dm_err_set(err, DM_ENOMEM, "pools: out of memory");
	size_t nws = 0, nk = 0;
	for (size_t i = 0; i < b->n; i++) {
		if (!b->lt[i].keep) continue;
		nk++;
		ws[nws++] = (wsum){b->lt[i].workload, b->lt[i].weight};
	}
	// per-workload totals of the kept weights, so each workload sums to 1
	qsort(ws, nws, sizeof *ws, cmp_wsum);
	size_t u = 0;
	for (size_t i = 0; i < nws; i++) {
		if (u && ws[u - 1].workload == ws[i].workload)
			ws[u - 1].sum += ws[i].sum;
		else
			ws[u++] = ws[i];
	}
	char tmpp[PATH_MAX + 48], tmpw[PATH_MAX + 48];
	snprintf(tmpp, sizeof tmpp, "%s.tmp", pool);
	snprintf(tmpw, sizeof tmpw, "%s.tmp", wp);
	FILE *fo = fopen(tmpp, "wb"), *fw = fopen(tmpw, "wb");
	dm_sample* x = malloc(sizeof *x);
	if (!fo || !fw || !x) rc = dm_err_set(err, DM_EIO, "cannot write %s", tmpp);
	size_t counts[3] = {0, 0, 0};
	uint32_t* fam[3];
	for (int k = 0; k < 3; k++) fam[k] = malloc((nk ? nk : 1) * sizeof(uint32_t));
	size_t nf[3] = {0, 0, 0};
	uint32_t nwl = 0;
	size_t outn = 0;
	for (size_t i = 0; !rc && i < b->n; i++) {
		if (!b->lt[i].keep) continue;
		if (fseeko(b->stage, (off_t) (i * sizeof *x), SEEK_SET) ||
			fread(x, sizeof *x, 1, b->stage) != 1) {
			rc = dm_err_set(err, DM_EIO, "pools: staging read failed");
			break;
		}
		wsum key = {b->lt[i].workload, 0}, *hit = bsearch(&key, ws, u, sizeof *ws, cmp_wsum);
		float w = hit && hit->sum > 0 ? (float) ((double) b->lt[i].weight / hit->sum) : 0;
		if (fwrite(x, sizeof *x, 1, fo) != 1 || fwrite(&w, 4, 1, fw) != 1)
			rc = dm_err_set(err, DM_EIO, "pools: write failed");
		int k = x->split == 0 ? 0 : (x->split == 1 && !dm_family_is_release(x->family)) ? 1 : 2;
		counts[k]++;
		if (fam[0] && fam[1] && fam[2]) fam[k][nf[k]++] = x->family;
		outn++;
	}
	for (size_t i = 0; i < u; i++) nwl++;
	if (fo && fclose(fo)) rc = rc ? rc : DM_EIO;
	if (fw && fclose(fw)) rc = rc ? rc : DM_EIO;
	free(x);
	free(ws);
	char shp[65] = "", shw[65] = "", sig[65] = "";
	if (!rc) rc = dm_sha256_file(tmpp, shp, NULL, err);
	if (!rc) rc = dm_sha256_file(tmpw, shw, NULL, err);
	if (!rc) {
		char cat[256];
		snprintf(cat, sizeof cat, "%s|%s|%s", DM_POOL_BUILDER, shp, shw);
		dm_sha256_hex(cat, strlen(cat), sig);
		dm_buf js = {0};
		dm_buf_printf(
			&js,
			"{\"builder\":\"%s\",\"kind\":\"%s\",\"samples\":%zu,\"train\":%zu,\"promotion\":%zu,"
			"\"release\":%zu,"
			"\"test\":0,\"train_families\":%u,\"promotion_families\":%u,\"release_families\":%u,"
			"\"family_cap\":%zu,\"workloads\":%u,\"snapshots\":%zu,\"sha256_pool\":\"%s\","
			"\"sha256_weights\":\"%s\",\"signature\":\"%s\"}\n",
			DM_POOL_BUILDER, b->kind == DM_POOL_ACCESS ? "access" : "mutation", outn, counts[0],
			counts[1], counts[2], fam[0] ? distinct(fam[0], nf[0]) : 0,
			fam[1] ? distinct(fam[1], nf[1]) : 0, fam[2] ? distinct(fam[2], nf[2]) : 0,
			b->family_cap, nwl, b->sources, shp, shw, sig
		);
		char want[48];
		snprintf(want, sizeof want, "dm_sample %zu\n", sizeof(dm_sample));
		rc = dm_write_file(fp, want, strlen(want), err);
		if (!rc) rc = dm_write_file(jp, js.p, js.n, err);
		dm_buf_free(&js);
	}
	for (int k = 0; k < 3; k++) free(fam[k]);
	if (!rc && (rename(tmpw, wp) || rename(tmpp, pool)))
		rc = dm_err_set(err, DM_EIO, "pools: rename failed: %s", strerror(errno));
	if (b->stage) {
		fclose(b->stage);
		b->stage = NULL;
		unlink(b->stage_path);
	}
	if (kept) *kept = outn;
	return rc;
}

// #endregion

// #region database build

typedef struct loaded {
	dm_buf bytes;
	dm_static* st;
	dm_mem cur, par, img;
	dm_alloc_map amap;
	int have_cur, have_par, have_img, have_map;
	const dm_mem* parp;
} loaded;

static void loaded_free(loaded* l) {
	if (l->have_map) dm_alloc_map_free(&l->amap);
	if (l->have_cur) dm_mem_free(&l->cur);
	if (l->have_par) dm_mem_free(&l->par);
	if (l->have_img) dm_mem_free(&l->img);
	if (l->st) dm_static_free(l->st);
	dm_buf_free(&l->bytes);
	memset(l, 0, sizeof *l);
}

typedef struct snaprow {
	int64_t id, binary, parent, ladder;
	char path[PATH_MAX];
	int ok;
} snaprow;

static int snaprow_cb(void* u, sqlite3_stmt* st) {
	snaprow* r = u;
	r->id = sqlite3_column_int64(st, 0);
	r->binary = sqlite3_column_int64(st, 1);
	r->parent = sqlite3_column_int64(st, 2);
	r->ladder = sqlite3_column_int64(st, 3);
	const unsigned char* p = sqlite3_column_text(st, 4);
	snprintf(r->path, sizeof r->path, "%s", p ? (const char*) p : "");
	r->ok = 1;
	return 1;
}

static int snap_info(dm_db* db, int64_t id, snaprow* r) {
	memset(r, 0, sizeof *r);
	dm_db_each(
		db,
		"SELECT id, binary, COALESCE(parent,0), COALESCE(ladder,0), path FROM snapshots WHERE id=?",
		"l", snaprow_cb, r, id
	);
	return r->ok ? 0 : -1;
}

// memories of one snapshot and its parent, the way the price stage loads them
static int load_snapshot(dm_db* db, const snaprow* r, loaded* l, dm_error* err) {
	memset(l, 0, sizeof *l);
	if (!dm_snapshot_path_ok(r->path))
		return dm_err_set(err, DM_EREFUSE, "snapshot %lld is outside ROOT", (long long) r->id);
	int rc = dm_binary_load(db, r->binary, &l->bytes, err);
	if (!rc) rc = dm_static_analyze(l->bytes.p, l->bytes.n, &l->st, err);
	if (!rc) {
		rc = dm_static_init_image(l->bytes.p, l->bytes.n, l->st, &l->img, err);
		l->have_img = rc == DM_OK;
	}
	if (!rc) rc = dm_snapshot_restore(db, r->id, r->path, err);
	if (!rc) {
		rc = dm_snapshot_load(r->path, &l->cur, err);
		l->have_cur = rc == DM_OK;
	}
	if (!rc && r->parent) {
		snaprow pr;
		if (snap_info(db, r->parent, &pr))
			return dm_err_set(err, DM_EINVAL, "parent of snapshot %lld is gone", (long long) r->id);
		if (pr.ladder == DM_LADDER_INIT && l->have_img) {
			l->parp = &l->img;
		}
		else if (pr.ladder != DM_LADDER_INIT) {
			if (!dm_snapshot_path_ok(pr.path))
				return dm_err_set(err, DM_EREFUSE, "parent snapshot is outside ROOT");
			rc = dm_snapshot_restore(db, pr.id, pr.path, err);
			if (!rc) rc = dm_snapshot_load(pr.path, &l->par, err);
			l->have_par = rc == DM_OK;
			if (l->have_par) l->parp = &l->par;
		}
	}
	if (!rc) {
		dm_error e;
		l->have_map = dm_alloc_recognize_snapshot(r->path, &l->cur, l->st, &l->amap, &e) == DM_OK;
	}
	return rc;
}

static int read_rows(const char* path, dm_buf* b, size_t* n) {
	if (dm_read_file(path, b, (size_t) -1 >> 2, NULL)) return -1;
	if (b->n < 24 || memcmp(b->p, "DMROWS01", 8)) return -1;
	uint32_t hdr[4];
	memcpy(hdr, b->p + 8, sizeof hdr);
	if (hdr[2] != sizeof(dm_row) || b->n < 24 + (size_t) hdr[3] * sizeof(dm_row)) return -1;
	*n = hdr[3];
	return 0;
}

static dm_m13_rec* read_sidecar(const char* keep, int64_t snap, size_t* n, dm_buf* b) {
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s/m13/rows/%lld.bin", keep, (long long) snap);
	*n = 0;
	if (dm_read_file(p, b, (size_t) -1 >> 2, NULL) || b->n < 24 || memcmp(b->p, "DMM13R01", 8))
		return NULL;
	uint32_t h[4];
	memcpy(h, b->p + 8, sizeof h);
	if (h[1] != sizeof(dm_m13_rec) || b->n < 24 + (size_t) h[2] * sizeof(dm_m13_rec)) return NULL;
	*n = h[2];
	return (dm_m13_rec*) (b->p + 24);
}

typedef struct wlrow {
	int64_t id, run_dyn, binary, family;
	int split, validation, synthetic;
} wlrow;

typedef struct wlacc {
	wlrow* v;
	size_t n, cap;
} wlacc;

static int wl_cb(void* u, sqlite3_stmt* st) {
	wlacc* a = u;
	if (a->n == a->cap) {
		size_t nc = a->cap ? a->cap * 2 : 64;
		wlrow* nv = realloc(a->v, nc * sizeof *nv);
		if (!nv) return 1;
		a->v = nv;
		a->cap = nc;
	}
	a->v[a->n++] = (wlrow){sqlite3_column_int64(st, 0), sqlite3_column_int64(st, 1),
						   sqlite3_column_int64(st, 2), sqlite3_column_int64(st, 3),
						   sqlite3_column_int(st, 4),   sqlite3_column_int(st, 5),
						   sqlite3_column_int(st, 6)};
	return 0;
}

static int last_counters(const char* dir, char* out, size_t n) {
	struct dirent** ls = NULL;
	int k = scandir(dir, &ls, NULL, alphasort), found = 0;
	for (int i = k - 1; i >= 0; i--) {
		const char *s = ls[i]->d_name, *suf = "-counters.bin";
		size_t len = strlen(s), sl = strlen(suf);
		if (!found && len > sl + 5 && !strcmp(s + len - sl, suf) && s[4] == '-') {
			snprintf(out, n, "%s/%s", dir, s);
			found = 1;
		}
		free(ls[i]);
	}
	free(ls);
	return found;
}

static int build_access(dm_db* db, const char* root, dm_error* err) {
	char keep[PATH_MAX], dir[PATH_MAX];
	snprintf(keep, sizeof keep, "%s/keep", root);
	snprintf(dir, sizeof dir, "%s/keep/discovery/access", root);
	wlacc w = {0};
	dm_db_each(
		db,
		"SELECT w.id, w.run_dyn, w.binary, COALESCE(b.family,0), COALESCE(b.split,0),"
		" COALESCE(b.validation,0), b.domain='synthetic' FROM workloads w JOIN binaries b ON "
		"b.id=w.binary"
		" WHERE w.ok=1 ORDER BY w.id",
		"", wl_cb, &w
	);
	dm_pool_build* b = dm_pool_build_new(DM_POOL_ACCESS, dir, 16000, err);
	if (!b) {
		free(w.v);
		return err->code;
	}
	int rc = DM_OK;
	size_t used = 0;
	for (size_t i = 0; !rc && i < w.n; i++) {
		const wlrow* x = &w.v[i];
		char cd[PATH_MAX], cf[PATH_MAX + 300];
		snprintf(cd, sizeof cd, "%s/m13/counters/w%lld", keep, (long long) x->id);
		if (!dm_sample_allowed(x->split, x->validation, x->synthetic) || x->split == 2 ||
			!last_counters(cd, cf, sizeof cf))
			continue;
		snaprow sr;
		memset(&sr, 0, sizeof sr);
		dm_db_each(
			db,
			"SELECT id, binary, COALESCE(parent,0), COALESCE(ladder,0), path FROM snapshots WHERE "
			"run_dyn=?"
			" AND binary=? AND ladder=5 ORDER BY id DESC LIMIT 1",
			"ll", snaprow_cb, &sr, x->run_dyn, x->binary
		);
		if (!sr.ok) continue;
		loaded l;
		memset(&l, 0, sizeof l);
		dm_mem cm = {0};
		dm_buf sb = {0};
		rc = dm_raw_image_load(cf, &cm, err);
		if (!rc) rc = load_snapshot(db, &sr, &l, err);
		if (!rc) {
			size_t nm = 0;
			const dm_m13_rec* m13 = read_sidecar(keep, sr.id, &nm, &sb);
			uint32_t np = l.cur.npages;
			uint64_t* reads = calloc(np ? np : 1, sizeof *reads);
			if (!reads) rc = dm_err_set(err, DM_ENOMEM, "pools: out of memory");
			for (uint32_t p = 0; !rc && p < np && p < (1u << 20); p++) {
				const uint8_t* pg =
					dm_mem_page(&cm, (uint32_t) (((uint64_t) DM_INSTR_READS + 8ull * p) / DM_PAGE));
				if (pg) memcpy(&reads[p], pg + (8ull * p) % DM_PAGE, 8);
			}
			dm_pool_snap ps = {
				.cur = &l.cur,
				.parent = l.parp,
				.module_img = l.have_img ? &l.img : NULL,
				.live = l.have_map ? &l.amap : NULL,
				.bin_id = (uint64_t) sr.binary,
				.snap_id = (uint32_t) sr.id,
				.family = (uint32_t) x->family,
				.workload = (uint32_t) x->id,
				.split = (uint8_t) x->split,
				.m13 = m13,
				.nm13 = nm,
				.reads = reads,
				.nreads = np,
				.hot_frac = 0.99
			};
			if (!rc) rc = dm_pool_build_add(b, &ps, err);
			if (!rc) used++;
			free(reads);
			fprintf(
				stderr, "pools access: workload %lld snapshot %lld staged %zu\n", (long long) x->id,
				(long long) sr.id, dm_pool_build_staged(b)
			);
		}
		dm_buf_free(&sb);
		dm_mem_free(&cm);
		loaded_free(&l);
		if (rc) {
			dm_log(
				DM_LOG_WARN, "pools access: workload %lld skipped: %s", (long long) x->id, err->msg
			);
			rc = DM_OK;
		}
	}
	free(w.v);
	size_t kept = 0;
	if (!used)
		rc = dm_err_set(err, DM_EINVAL, "pools access: no workload with counters could be built");
	if (!rc) rc = dm_pool_build_finish(b, &kept, err);
	dm_pool_build_free(b);
	if (!rc) fprintf(stderr, "pools access: %zu samples from %zu workloads\n", kept, used);
	return rc;
}

typedef struct chainrow {
	int64_t id;
	int split, validation;
} chainrow;

typedef struct chainacc {
	chainrow* v;
	size_t n, cap;
} chainacc;

static int chain_cb(void* u, sqlite3_stmt* st) {
	chainacc* a = u;
	if (a->n == a->cap) {
		size_t nc = a->cap ? a->cap * 2 : 64;
		chainrow* nv = realloc(a->v, nc * sizeof *nv);
		if (!nv) return 1;
		a->v = nv;
		a->cap = nc;
	}
	a->v[a->n++] = (chainrow){
		sqlite3_column_int64(st, 0), sqlite3_column_int(st, 1), sqlite3_column_int(st, 2)
	};
	return 0;
}

typedef struct keyrow {
	int64_t run_dyn, binary, family;
	int split, validation, synthetic;
} keyrow;

typedef struct keyacc {
	keyrow* v;
	size_t n, cap;
} keyacc;

static int key_cb(void* u, sqlite3_stmt* st) {
	keyacc* a = u;
	if (a->n == a->cap) {
		size_t nc = a->cap ? a->cap * 2 : 64;
		keyrow* nv = realloc(a->v, nc * sizeof *nv);
		if (!nv) return 1;
		a->v = nv;
		a->cap = nc;
	}
	a->v[a->n++] = (keyrow){sqlite3_column_int64(st, 0), sqlite3_column_int64(st, 1),
							sqlite3_column_int64(st, 2), sqlite3_column_int(st, 3),
							sqlite3_column_int(st, 4),   sqlite3_column_int(st, 5)};
	return 0;
}

typedef struct cursor {
	long long run, bin;
	size_t n, sources;
} cursor;

static int cursor_read(const char* path, cursor* c) {
	FILE* f = fopen(path, "r");
	if (!f) return 0;
	int ok = fscanf(f, "%lld %lld %zu %zu", &c->run, &c->bin, &c->n, &c->sources) == 4;
	fclose(f);
	return ok;
}

// the chain (run, bin) and everything before it is staged and synced
static int cursor_write(dm_pool_build* b, const char* path, long long run, long long bin) {
	size_t n, src;
	if (dm_pool_build_sync(b, &n, &src)) return DM_EIO;
	char tmp[PATH_MAX + 8];
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	FILE* f = fopen(tmp, "w");
	if (!f) return DM_EIO;
	int ok = fprintf(f, "%lld %lld %zu %zu\n", run, bin, n, src) > 0;
	ok = !fflush(f) && !fsync(fileno(f)) && ok;
	fclose(f);
	return ok && !rename(tmp, path) ? DM_OK : DM_EIO;
}

// chains of Q4 adapter workloads (ladder 5) and of Q3 or better corpus binaries (ladders 0 to 3); a
// cursor after each chain lets a restarted daemon resume instead of starting over
static int build_mutation(dm_db* db, const char* root, dm_error* err) {
	char keep[PATH_MAX], dir[PATH_MAX], cpath[PATH_MAX + 32], ltp[PATH_MAX + 32];
	snprintf(keep, sizeof keep, "%s/keep", root);
	snprintf(dir, sizeof dir, "%s/keep/discovery/mutation", root);
	snprintf(cpath, sizeof cpath, "%s/pool.cursor", dir);
	snprintf(ltp, sizeof ltp, "%s/pool.stage.lt", dir);
	cursor cur = {0, 0, 0, 0};
	int resume = cursor_read(cpath, &cur) && cur.n > 0;
	keyacc k = {0};
	dm_db_each(
		db,
		"SELECT DISTINCT sn.run_dyn, sn.binary, COALESCE(b.family,0), COALESCE(b.split,0),"
		" COALESCE(b.validation,0), b.domain='synthetic' FROM snapshots sn JOIN binaries b ON "
		"b.id=sn.binary"
		" WHERE sn.status='priced' AND sn.parent IS NOT NULL AND ((sn.ladder=5 AND EXISTS (SELECT "
		"1 FROM workloads"
		" w WHERE w.run_dyn=sn.run_dyn AND w.q=4)) OR (sn.ladder BETWEEN 0 AND 3 AND b.q>=3)) "
		"ORDER BY"
		" sn.run_dyn, sn.binary",
		"", key_cb, &k
	);
	dm_pool_build* b =
		dm_pool_build_open(DM_POOL_MUTATION, dir, 3000, resume ? cur.n : 0, cur.sources, err);
	if (!b && resume) {
		dm_log(DM_LOG_WARN, "pools mutation: %s; starting over", err->msg);
		resume = 0;
		*err = (dm_error){0};
		b = dm_pool_build_new(DM_POOL_MUTATION, dir, 3000, err);
	}
	if (!b) {
		free(k.v);
		return err->code;
	}
	if (resume)
		dm_log(
			DM_LOG_INFO, "pools mutation: resuming after chain %lld binary %lld with %zu staged",
			cur.run, cur.bin, cur.n
		);
	int rc = DM_OK;
	size_t used = resume ? 1 : 0;
	for (size_t i = 0; !rc && i < k.n; i++) {
		const keyrow* x = &k.v[i];
		if (resume && (x->run_dyn < cur.run || (x->run_dyn == cur.run && x->binary <= cur.bin)))
			continue;
		if (!dm_sample_allowed(x->split, x->validation, x->synthetic) || x->split == 2) continue;
		chainacc ch = {0};
		dm_db_each(
			db,
			"SELECT id, 0, 0 FROM snapshots WHERE run_dyn=? AND binary=? AND status='priced' AND "
			"ladder<>4 ORDER BY id",
			"ll", chain_cb, &ch, x->run_dyn, x->binary
		);
		if (ch.n < 3) {
			free(ch.v);
			continue;
		}
		uint16_t* chg = calloc(1u << 20, sizeof *chg);
		float* rate = calloc(1u << 20, sizeof *rate);
		size_t m = 0;
		uint32_t maxp = 0;
		if (!chg || !rate) rc = dm_err_set(err, DM_ENOMEM, "pools: out of memory");
		for (size_t c = 0; !rc && c < ch.n; c++) {
			char rp[PATH_MAX];
			dm_buf rb = {0};
			size_t nr = 0;
			snprintf(rp, sizeof rp, "%s/rows/%lld.bin", keep, (long long) ch.v[c].id);
			if (read_rows(rp, &rb, &nr)) {
				dm_buf_free(&rb);
				continue;
			}
			const dm_row* rows = (const dm_row*) (rb.p + 24);
			dm_pool_rates_add(chg, 1u << 20, rows, nr);
			for (size_t q = 0; q < nr; q++)
				if (rows[q].page + 1 > maxp) maxp = rows[q].page + 1;
			m++;
			dm_buf_free(&rb);
		}
		for (uint32_t p = 0; !rc && p < maxp; p++)
			rate[p] = chg[p] >= 2 && m ? (float) chg[p] / (float) m : 0;
		for (size_t c = 1; !rc && c < ch.n; c++) {
			snaprow sr;
			loaded l;
			// a stopping daemon refuses restores; leave the chain unstaged so the resumed build
			// redoes it
			if (dm_stop_flag) {
				rc = dm_err_set(err, DM_EREFUSE, "pools mutation: stopping");
				break;
			}
			if (snap_info(db, ch.v[c].id, &sr)) continue;
			memset(&l, 0, sizeof l);
			rc = load_snapshot(db, &sr, &l, err);
			if (!rc && l.parp) {
				dm_pool_snap ps = {
					.cur = &l.cur,
					.parent = l.parp,
					.module_img = l.have_img ? &l.img : NULL,
					.live = l.have_map ? &l.amap : NULL,
					.bin_id = (uint64_t) sr.binary,
					.snap_id = (uint32_t) sr.id,
					.family = (uint32_t) x->family,
					.workload = (uint32_t) x->run_dyn,
					.split = (uint8_t) x->split,
					.rate = rate,
					.nrate = maxp
				};
				rc = dm_pool_build_add(b, &ps, err);
				fprintf(
					stderr, "pools mutation: chain %lld snapshot %lld staged %zu\n",
					(long long) x->run_dyn, (long long) sr.id, dm_pool_build_staged(b)
				);
			}
			loaded_free(&l);
			if (rc && dm_stop_flag) break;
			if (rc) {
				dm_log(
					DM_LOG_WARN, "pools mutation: snapshot %lld skipped: %s", (long long) sr.id,
					err->msg
				);
				rc = DM_OK;
			}
		}
		used++;
		free(chg);
		free(rate);
		free(ch.v);
		if (!rc && cursor_write(b, cpath, x->run_dyn, x->binary))
			dm_log(
				DM_LOG_WARN, "pools mutation: cannot write %s; a restart would start over", cpath
			);
	}
	free(k.v);
	size_t kept = 0;
	if (!used) rc = dm_err_set(err, DM_EINVAL, "pools mutation: no chain could be built");
	if (!rc) rc = dm_pool_build_finish(b, &kept, err);
	dm_pool_build_free(b);
	if (!rc) {
		unlink(cpath);
		unlink(ltp);
		fprintf(stderr, "pools mutation: %zu samples from %zu chains\n", kept, used);
	}
	return rc;
}

int dm_pools_build(struct dm_db* db, const char* which, dm_error* err) {
	const char* root = dm_root();
	int all = !which || !strcmp(which, "all");
	if (!all && strcmp(which, "access") && strcmp(which, "mutation") && strcmp(which, "q4"))
		return dm_err_set(
			err, DM_EINVAL, "pools: unknown pool %s (access, mutation, q4 or all)", which
		);
	// every build writes the same staging files; two at once interleaved them (2026-11-27)
	char dir[PATH_MAX], lp[PATH_MAX + 16];
	snprintf(dir, sizeof dir, "%s/keep/discovery", root);
	snprintf(lp, sizeof lp, "%s/pools.lock", dir);
	int mrc = dm_mkdir_p(dir, err);
	if (mrc) return mrc;
	int lock = open(lp, O_RDWR | O_CREAT | O_CLOEXEC, 0664);
	if (lock < 0) return dm_err_set(err, DM_EIO, "pools: cannot open %s: %s", lp, strerror(errno));
	if (flock(lock, LOCK_EX | LOCK_NB)) {
		close(lock);
		return dm_err_set(err, DM_EREFUSE, "pools: another pools build holds %s", lp);
	}
	long q = dm_pool_q4_refresh(db, root, err);
	int rc = q < 0 ? (int) q : DM_OK;
	if (!rc) fprintf(stderr, "pools: %ld Q4 snapshots listed in keep/discovery/q4.u32\n", q);
	if (!rc && (all || !strcmp(which, "access"))) rc = build_access(db, root, err);
	if (!rc && (all || !strcmp(which, "mutation"))) rc = build_mutation(db, root, err);
	close(lock);
	return rc;
}

// #endregion
