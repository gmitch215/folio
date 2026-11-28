#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../../vendor/cjson/cJSON.h"
#include "instr.h"
#include "log.h"
#include "m13sim.h"
#include "safeio.h"
#include "util.h"

#define SIM_IDS (1u << 20) // page ids the counter tables hold
#define SIM_BURST 16u      // writes to one page within a window that count as a burst
#define SIM_CLASS_MAX (16u << 20)
#define SIM_REPORT_MAX (4u << 20)
#define SIM_COUNTERS_MAX (64u << 20)

static const char* const PRED_NAME[DM_NPRED] = {"zero",  "const", "module",  "temporal", "tdelta",
												"match", "lut",   "stride1", "stridec",  "up",
												"med",   "w32",   "w64",     "zstd1",    "raw"};
static const char* const REPL_NAME[DM_SIM_N_REPL] = {"lru", "lfu", "belady", "region"};
static const uint32_t FRAC_K[4] = {1, 4, 16, 64}; // frame budgets as k/64 of the distinct pages
static const double BUDGET[3] = {0.05, 0.10, 0.25};
static const char* const BUDGET_KEY[3] = {"overhead_5pct", "overhead_10pct", "overhead_25pct"};

// #region one policy

typedef struct sim_e {
	uint64_t k1, k2;
	uint32_t id, ver;
} sim_e;

typedef struct sim_h {
	sim_e* a;
	size_t n, cap;
} sim_h;

static int e_less(const sim_e* a, const sim_e* b) {
	return a->k1 != b->k1 ? a->k1 < b->k1 : a->k2 < b->k2;
}

static int h_push(sim_h* h, sim_e e) {
	if (h->n == h->cap) {
		size_t nc = h->cap ? 2 * h->cap : 1024;
		sim_e* q = realloc(h->a, nc * sizeof *q);
		if (!q) return DM_ENOMEM;
		h->a = q;
		h->cap = nc;
	}
	size_t i = h->n++;
	for (; i && e_less(&e, &h->a[(i - 1) / 2]); i = (i - 1) / 2) h->a[i] = h->a[(i - 1) / 2];
	h->a[i] = e;
	return DM_OK;
}

// the smallest key; the heap must not be empty
static sim_e h_pop(sim_h* h) {
	sim_e top = h->a[0], e = h->a[--h->n];
	size_t i = 0;
	for (;;) {
		size_t c = 2 * i + 1;
		if (c >= h->n) break;
		if (c + 1 < h->n && e_less(&h->a[c + 1], &h->a[c])) c++;
		if (!e_less(&h->a[c], &e)) break;
		h->a[i] = h->a[c];
		i = c;
	}
	if (h->n) h->a[i] = e;
	return top;
}

static void finish_row(
	dm_sim_row* r, const dm_sim_costs* c, uint32_t npages, uint64_t n, uint64_t psum, double decode
) {
	double per_direct = c->direct_ns > c->native_ns ? c->direct_ns - c->native_ns : 0;
	double extra = decode + (double) r->direct_reads * per_direct;
	double scale = c->access_scale > 0 ? c->access_scale : 1;
	double base = (double) n * c->base_ns;
	r->expansion = n ? (double) npages * DM_PAGE / ((double) psum / (double) n) : 0;
	r->overhead = base > 0 ? extra / (base * scale) : 0;
	r->overhead_upper = base > 0 ? extra / base : 0;
}

// page-granular policies: a miss materialises the page; eviction takes the least recent (LRU), the
// least frequent then least recent (LFU) or the one reused farthest away (Belady, from the trace)
static int sim_pages(
	const dm_sim_access* t, size_t n, const dm_sim_page* pg, uint32_t npages, int repl,
	unsigned flags, uint32_t frames, const dm_sim_costs* c, dm_sim_row* out
) {
	int rc = DM_OK;
	uint8_t *res = calloc(npages, 1), *pin = calloc(npages, 1), *dty = calloc(npages, 1);
	uint32_t* ver = calloc(npages, sizeof *ver);
	uint64_t *cnt = calloc(npages, sizeof *cnt), *nxt = NULL, *seen = NULL;
	sim_h h = {0};
	if (!res || !pin || !dty || !ver || !cnt) rc = DM_ENOMEM;
	if (!rc && repl == DM_SIM_BELADY) {
		nxt = malloc((n + 1) * sizeof *nxt);
		seen = malloc((size_t) npages * sizeof *seen);
		if (!nxt || !seen)
			rc = DM_ENOMEM;
		else {
			for (uint32_t p = 0; p < npages; p++) seen[p] = UINT64_MAX;
			for (size_t i = n; i-- > 0;) {
				nxt[i] = seen[t[i].page];
				seen[t[i].page] = i;
			}
		}
	}
	uint64_t tot = 0, res_bytes = 0, nres = 0, psum = 0, hits = 0, mat = 0, dr = 0, wb = 0, ov = 0;
	double decode = 0;
	for (uint32_t p = 0; p < npages; p++) tot += pg[p].bytes;
	for (size_t i = 0; !rc && i < n; i++) {
		uint32_t p = t[i].page;
		int w = t[i].write != 0;
		ver[p]++;
		cnt[p]++;
		if (!res[p] && !w && (flags & DM_SIM_DIRECT) && pg[p].direct) {
			dr++;
		}
		else {
			if (res[p]) {
				hits++;
			}
			else {
				mat++;
				decode += c->decode_ns[pg[p].pred];
				if (nres >= frames) {
					int found = 0;
					while (h.n && !found) {
						sim_e e = h_pop(&h);
						if (!res[e.id] || pin[e.id] || e.ver != ver[e.id]) continue;
						found = 1;
						res[e.id] = 0;
						nres--;
						res_bytes -= pg[e.id].bytes;
						if (dty[e.id]) wb++;
						dty[e.id] = 0;
					}
					if (!found) ov++;
				}
				res[p] = 1;
				nres++;
				res_bytes += pg[p].bytes;
			}
			if (w) {
				dty[p] = 1;
				if (flags & DM_SIM_WRITE_NATIVE) pin[p] = 1;
			}
			if (!pin[p]) {
				sim_e e = {.id = p, .ver = ver[p]};
				if (repl == DM_SIM_LRU)
					e.k1 = i;
				else if (repl == DM_SIM_LFU) {
					e.k1 = cnt[p];
					e.k2 = i;
				}
				else
					e.k1 = UINT64_MAX - nxt[i];
				if ((rc = h_push(&h, e))) break;
			}
		}
		psum += (uint64_t) DM_PAGE * nres + (tot - res_bytes);
	}
	if (!rc) {
		out->repl = repl;
		out->flags = flags;
		out->frames = frames;
		out->accesses = n;
		out->hits = hits;
		out->materialisations = mat;
		out->direct_reads = dr;
		out->writebacks = wb;
		out->overflow = ov;
		finish_row(out, c, npages, n, psum, decode);
	}
	free(res);
	free(pin);
	free(dty);
	free(ver);
	free(cnt);
	free(nxt);
	free(seen);
	free(h.a);
	return rc;
}

// region leases: a miss leases the whole region (every page of it materialised); the frame budget
// buys frames / DM_SIM_REGION_PAGES regions, least recently used out first
static int sim_regions(
	const dm_sim_access* t, size_t n, const dm_sim_page* pg, uint32_t npages, uint32_t frames,
	const dm_sim_costs* c, dm_sim_row* out
) {
	const uint32_t R = DM_SIM_REGION_PAGES;
	uint32_t nreg = (npages + R - 1) / R, cap = frames / R ? frames / R : 1;
	uint8_t *res = calloc(nreg, 1), *dty = calloc(nreg, 1);
	uint32_t *ver = calloc(nreg, sizeof *ver), *rp = calloc(nreg, sizeof *rp);
	uint64_t* rb = calloc(nreg, sizeof *rb);
	double* rd = calloc(nreg, sizeof *rd);
	sim_h h = {0};
	int rc = !res || !dty || !ver || !rp || !rb || !rd ? DM_ENOMEM : DM_OK;
	uint64_t tot = 0, nres = 0, npg = 0, res_bytes = 0, psum = 0, hits = 0, mat = 0, wb = 0;
	double decode = 0;
	for (uint32_t p = 0; !rc && p < npages; p++) {
		uint32_t u = p / R;
		rp[u]++;
		rb[u] += pg[p].bytes;
		rd[u] += c->decode_ns[pg[p].pred];
		tot += pg[p].bytes;
	}
	for (size_t i = 0; !rc && i < n; i++) {
		uint32_t u = t[i].page / R;
		ver[u]++;
		if (res[u]) {
			hits++;
		}
		else {
			mat += rp[u];
			decode += rd[u];
			if (nres >= cap) {
				int found = 0;
				while (h.n && !found) {
					sim_e e = h_pop(&h);
					if (!res[e.id] || e.ver != ver[e.id]) continue;
					found = 1;
					res[e.id] = 0;
					nres--;
					npg -= rp[e.id];
					res_bytes -= rb[e.id];
					if (dty[e.id]) wb++;
					dty[e.id] = 0;
				}
			}
			res[u] = 1;
			nres++;
			npg += rp[u];
			res_bytes += rb[u];
		}
		if (t[i].write) dty[u] = 1;
		sim_e e = {.k1 = i, .id = u, .ver = ver[u]};
		if ((rc = h_push(&h, e))) break;
		psum += (uint64_t) DM_PAGE * npg + (tot - res_bytes);
	}
	if (!rc) {
		out->repl = DM_SIM_REGION;
		out->flags = 0;
		out->frames = frames;
		out->accesses = n;
		out->hits = hits;
		out->materialisations = mat;
		out->direct_reads = 0;
		out->writebacks = wb;
		out->overflow = 0;
		finish_row(out, c, npages, n, psum, decode);
	}
	free(res);
	free(dty);
	free(ver);
	free(rp);
	free(rb);
	free(rd);
	free(h.a);
	return rc;
}

int dm_m13sim_policy(
	const dm_sim_access* t, size_t n, const dm_sim_page* pg, uint32_t npages, int repl,
	unsigned flags, uint32_t frames, const dm_sim_costs* c, dm_sim_row* out
) {
	if ((n && !t) || !pg || !npages || !c || !out || frames < 1) return DM_EINVAL;
	if (repl < 0 || repl >= DM_SIM_N_REPL) return DM_EINVAL;
	for (size_t i = 0; i < n; i++)
		if (t[i].page >= npages) return DM_EINVAL;
	memset(out, 0, sizeof *out);
	if (repl == DM_SIM_REGION) return sim_regions(t, n, pg, npages, frames, c, out);
	return sim_pages(t, n, pg, npages, repl, flags, frames, c, out);
}

static long pick(const dm_sim_row* rows, size_t n, double budget, int upper) {
	long best = -1;
	for (size_t i = 0; i < n; i++) {
		double o = upper ? rows[i].overhead_upper : rows[i].overhead;
		if (!(o <= budget)) continue;
		double ob = best < 0 ? 0 : upper ? rows[best].overhead_upper : rows[best].overhead;
		if (best < 0 || rows[i].expansion > rows[best].expansion ||
			(rows[i].expansion == rows[best].expansion && o < ob))
			best = (long) i;
	}
	return best;
}

long dm_m13sim_pick(const dm_sim_row* rows, size_t n, double budget) {
	return pick(rows, n, budget, 0);
}

long dm_m13sim_pick_upper(const dm_sim_row* rows, size_t n, double budget) {
	return pick(rows, n, budget, 1);
}

// #endregion

// #region counters to windows and trace

typedef struct sim_win {
	char name[64];
	uint32_t seq;
	uint64_t accesses, samples, lost, touched, written, max_writes, bursts;
	uint64_t entering, leaving, sites;
	int has_prev;
	double top8;
} sim_win;

typedef struct sim_trace {
	dm_sim_access* a;
	size_t n, cap;
} sim_trace;

static uint64_t rd64(const dm_buf* b, uint64_t off) {
	uint64_t v = 0;
	if (off > b->n || b->n - off < 8) return 0;
	for (int i = 7; i >= 0; i--) v = v << 8 | b->p[off + (uint64_t) i];
	return v;
}

static uint32_t rd32(const dm_buf* b, uint64_t off) {
	return (uint32_t) rd64(b, off) & 0xffffffffu;
}

static int tr_add(sim_trace* tr, dm_sim_access a) {
	if (tr->n == tr->cap) {
		size_t nc = tr->cap ? 2 * tr->cap : 4096;
		dm_sim_access* q = realloc(tr->a, nc * sizeof *q);
		if (!q) return DM_ENOMEM;
		tr->a = q;
		tr->cap = nc;
	}
	tr->a[tr->n++] = a;
	return DM_OK;
}

static int window(
	const dm_buf* pv, const dm_buf* cu, uint8_t* wp, uint8_t* wc, sim_win* w, sim_trace* tr,
	dm_error* err
) {
	uint64_t t0 = rd64(pv, DM_INSTR_TICK), t1 = rd64(cu, DM_INSTR_TICK);
	uint64_t h0 = rd64(pv, DM_INSTR_HEAD), h1 = rd64(cu, DM_INSTR_HEAD);
	if (t1 < t0 || h1 < h0)
		return dm_err_set(err, DM_EINVAL, "m13 simulate: counters went backwards");
	w->accesses = t1 - t0;
	w->samples = h1 - h0;
	w->lost = w->samples > DM_INSTR_TRACE_CAP ? w->samples - DM_INSTR_TRACE_CAP : 0;

	memset(wc, 0, SIM_IDS / 8);
	for (uint32_t p = 0; p < SIM_IDS; p++) {
		uint64_t r0 = rd64(pv, DM_INSTR_READS + 8u * p), r1 = rd64(cu, DM_INSTR_READS + 8u * p);
		uint64_t x0 = rd64(pv, DM_INSTR_WRITES + 8u * p), x1 = rd64(cu, DM_INSTR_WRITES + 8u * p);
		if (r1 < r0 || x1 < x0)
			return dm_err_set(err, DM_EINVAL, "m13 simulate: page counters went backwards");
		uint64_t dw = x1 - x0;
		if (r1 != r0 || dw) wc[p >> 3] |= (uint8_t) (1u << (p & 7));
		if (dw) {
			w->written++;
			if (dw > w->max_writes) w->max_writes = dw;
			if (dw >= SIM_BURST) w->bursts++;
		}
	}
	for (uint32_t i = 0; i < SIM_IDS / 8; i++) {
		w->touched += (uint64_t) __builtin_popcount(wc[i]);
		if (w->has_prev) {
			w->entering += (uint64_t) __builtin_popcount(wc[i] & ~wp[i]);
			w->leaving += (uint64_t) __builtin_popcount(wp[i] & ~wc[i]);
		}
	}

	uint64_t ns = rd64(cu, DM_INSTR_HDR);
	if (ns > DM_INSTR_SITE_CAP) ns = DM_INSTR_SITE_CAP;
	uint64_t top[8] = {0}, all = 0;
	for (uint64_t s = 0; s < ns; s++) {
		uint64_t s0 = rd64(pv, DM_INSTR_SITES + 8 * s), s1 = rd64(cu, DM_INSTR_SITES + 8 * s);
		if (s1 < s0)
			return dm_err_set(err, DM_EINVAL, "m13 simulate: site counters went backwards");
		uint64_t d = s1 - s0;
		if (!d) continue;
		w->sites++;
		all += d;
		int k = 7;
		if (d <= top[k]) continue;
		for (; k > 0 && d > top[k - 1]; k--) top[k] = top[k - 1];
		top[k] = d;
	}
	uint64_t sum8 = 0;
	for (int k = 0; k < 8; k++) sum8 += top[k];
	w->top8 = all ? (double) sum8 / (double) all : 0;

	uint64_t from = h0;
	if (w->lost) from = h1 - DM_INSTR_TRACE_CAP;
	if (w->lost) tr->n = 0;
	for (uint64_t s = from; s < h1; s++) {
		uint32_t e = rd32(cu, DM_INSTR_TRACE + 4 * (s & (DM_INSTR_TRACE_CAP - 1)));
		dm_sim_access a = {.page = e & 0x7fffffffu, .write = (uint8_t) (e >> 31)};
		int rc = tr_add(tr, a);
		if (rc) return dm_err_set(err, rc, "m13 simulate: out of memory for the trace");
	}
	return DM_OK;
}

static int counter_names(const char* dir, char*** out, size_t* n, dm_error* err) {
	struct dirent** ls = NULL;
	int k = scandir(dir, &ls, NULL, alphasort);
	if (k < 0) return dm_err_set(err, DM_EIO, "m13 simulate: cannot list %s", dir);
	*out = calloc((size_t) k + 1, sizeof **out);
	*n = 0;
	if (!*out) {
		for (int i = 0; i < k; i++) free(ls[i]);
		free(ls);
		return dm_err_set(err, DM_ENOMEM, "m13 simulate: out of memory");
	}
	for (int i = 0; i < k; i++) {
		const char *s = ls[i]->d_name, *suf = "-counters.bin";
		size_t len = strlen(s), sl = strlen(suf);
		if (len > sl + 5 && !strcmp(s + len - sl, suf) && s[4] == '-') (*out)[(*n)++] = strdup(s);
		free(ls[i]);
	}
	free(ls);
	return DM_OK;
}

// #endregion

// #region inputs

static int load_classes(const char* path, dm_sim_page** out, uint32_t* np, dm_error* err) {
	dm_buf b = {0};
	int rc = dm_read_file(path, &b, SIM_CLASS_MAX, err);
	if (rc) return rc;
	if (!b.n || b.n % 8 || b.n / 8 > SIM_IDS) {
		dm_buf_free(&b);
		return dm_err_set(
			err, DM_EINVAL, "%s: a class table is 8 bytes a page, 1 to 2^20 pages", path
		);
	}
	*np = (uint32_t) (b.n / 8);
	*out = calloc(*np, sizeof **out);
	if (!*out) {
		dm_buf_free(&b);
		return dm_err_set(err, DM_ENOMEM, "m13 simulate: out of memory");
	}
	for (uint32_t p = 0; p < *np; p++) {
		const uint8_t* r = b.p + 8 * (size_t) p;
		(*out)[p].bytes =
			(uint32_t) r[0] | (uint32_t) r[1] << 8 | (uint32_t) r[2] << 16 | (uint32_t) r[3] << 24;
		(*out)[p].direct = r[4];
		(*out)[p].pred = r[5];
		if (r[4] > 1 || r[5] >= DM_NPRED) {
			dm_buf_free(&b);
			free(*out);
			*out = NULL;
			return dm_err_set(err, DM_EINVAL, "%s: page %u has a bad class", path, p);
		}
	}
	dm_buf_free(&b);
	return DM_OK;
}

static double num_of(const cJSON* o, const char* key) {
	const cJSON* x = cJSON_GetObjectItemCaseSensitive(o, key);
	return cJSON_IsNumber(x) ? x->valuedouble : NAN;
}

static int load_costs(const char* path, double base_ns, dm_sim_costs* c, dm_error* err) {
	dm_buf b = {0};
	int rc = dm_read_file(path, &b, SIM_REPORT_MAX, err);
	if (rc) return rc;
	cJSON* j = b.p ? cJSON_ParseWithLength((const char*) b.p, b.n) : NULL;
	dm_buf_free(&b);
	if (!j) return dm_err_set(err, DM_EINVAL, "%s: not an M13 report", path);
	const cJSON* g = cJSON_GetObjectItemCaseSensitive(j, "get_ns_median");
	const cJSON* d = cJSON_GetObjectItemCaseSensitive(j, "full_decode_ns_median");
	c->native_ns = num_of(g, "raw");
	c->direct_ns = num_of(g, "direct_sparse_k300");
	int bad = !(c->native_ns > 0) || !(c->direct_ns > 0);
	for (int p = 0; p < DM_NPRED; p++) {
		c->decode_ns[p] = num_of(d, PRED_NAME[p]);
		bad = bad || !(c->decode_ns[p] > 0);
	}
	c->base_ns = base_ns > 0 ? base_ns : c->native_ns;
	c->access_scale = DM_INSTR_SAMPLE_EVERY;
	cJSON_Delete(j);
	return bad ? dm_err_set(
					 err, DM_EINVAL, "%s: get_ns_median or full_decode_ns_median missing", path
				 )
			   : DM_OK;
}

// #endregion

// #region output

static cJSON* row_json(const dm_sim_row* r, uint32_t k) {
	const double S = DM_INSTR_SAMPLE_EVERY;
	char frac[16];
	snprintf(frac, sizeof frac, "%u/64", k);
	cJSON* o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "policy", REPL_NAME[r->repl]);
	cJSON_AddBoolToObject(o, "direct", (r->flags & DM_SIM_DIRECT) != 0);
	cJSON_AddBoolToObject(o, "write_native", (r->flags & DM_SIM_WRITE_NATIVE) != 0);
	cJSON_AddNumberToObject(o, "frames", r->frames);
	cJSON_AddStringToObject(o, "frame_fraction", frac);
	cJSON_AddNumberToObject(o, "accesses_est", (double) r->accesses * S);
	cJSON_AddNumberToObject(o, "hits_est", (double) r->hits * S);
	cJSON_AddNumberToObject(o, "materialisations_est", (double) r->materialisations * S);
	cJSON_AddNumberToObject(o, "direct_reads_est", (double) r->direct_reads * S);
	cJSON_AddNumberToObject(o, "writebacks_est", (double) r->writebacks * S);
	cJSON_AddNumberToObject(o, "overflow_est", (double) r->overflow * S);
	cJSON_AddNumberToObject(o, "expansion", r->expansion);
	cJSON_AddNumberToObject(o, "overhead", r->overhead);
	cJSON_AddNumberToObject(o, "overhead_upper", r->overhead_upper);
	return o;
}

static int median_bucket(const uint64_t* h, int nb) {
	uint64_t tot = 0, run = 0;
	for (int i = 0; i < nb; i++) tot += h[i];
	for (int i = 0; i < nb && tot; i++) {
		run += h[i];
		if (2 * run >= tot) return i;
	}
	return -1;
}

// reuse distances in distinct pages as log2 buckets (bucket 0 is distance 0)
static void reuse(
	const sim_trace* tr, uint64_t* hist, int nb, uint64_t* cold, uint32_t* distinct, int* ok
) {
	uint64_t* last = malloc((size_t) SIM_IDS * sizeof *last);
	int64_t* bit = calloc(tr->n + 1, sizeof *bit);
	*ok = last && bit;
	if (!*ok) {
		free(last);
		free(bit);
		return;
	}
	for (uint32_t p = 0; p < SIM_IDS; p++) last[p] = UINT64_MAX;
	for (size_t i = 0; i < tr->n; i++) {
		uint32_t p = tr->a[i].page;
		size_t x = i + 1;
		if (last[p] == UINT64_MAX) {
			(*cold)++;
		}
		else {
			// marks in (last, i): the distinct pages since the last access
			size_t l = last[p] + 1;
			int64_t d = 0;
			for (size_t j = i; j > 0; j -= j & (~j + 1)) d += bit[j];
			for (size_t j = l; j > 0; j -= j & (~j + 1)) d -= bit[j];
			int b = 0;
			for (uint64_t v = (uint64_t) d + 1; v > 1; v >>= 1) b++;
			hist[b < nb ? b : nb - 1]++;
			for (size_t j = l; j <= tr->n; j += j & (~j + 1)) bit[j]--;
		}
		for (size_t j = x; j <= tr->n; j += j & (~j + 1)) bit[j]++;
		last[p] = i;
	}
	for (uint32_t p = 0; p < SIM_IDS; p++)
		if (last[p] != UINT64_MAX) (*distinct)++;
	free(last);
	free(bit);
}

// #endregion

int dm_m13sim_workload(
	const char* keep, uint64_t workload, const char* classes, const char* report, double base_ns,
	dm_error* err
) {
	char dir[PATH_MAX], outdir[PATH_MAX], out[PATH_MAX];
	snprintf(dir, sizeof dir, "%s/m13/counters/w%llu", keep, (unsigned long long) workload);
	char** names = NULL;
	size_t nf = 0;
	int rc = counter_names(dir, &names, &nf, err);
	if (!rc && nf < 2)
		rc = dm_err_set(err, DM_EINVAL, "m13 simulate: %s holds %zu boundaries, need two", dir, nf);
	if (rc) goto done;

	size_t nw = nf - 1;
	sim_win* wins = calloc(nw, sizeof *wins);
	uint8_t *wp = calloc(SIM_IDS / 8, 1), *wc = calloc(SIM_IDS / 8, 1);
	sim_trace tr = {0};
	dm_buf pv = {0}, cu = {0};
	if (!wins || !wp || !wc) rc = dm_err_set(err, DM_ENOMEM, "m13 simulate: out of memory");
	char path[PATH_MAX];
	if (!rc) {
		snprintf(path, sizeof path, "%s/%s", dir, names[0]);
		rc = dm_read_file(path, &pv, SIM_COUNTERS_MAX, err);
	}
	for (size_t k = 1; !rc && k < nf; k++) {
		snprintf(path, sizeof path, "%s/%s", dir, names[k]);
		rc = dm_read_file(path, &cu, SIM_COUNTERS_MAX, err);
		sim_win* w = &wins[k - 1];
		if (!rc) {
			const char* dash = strchr(names[k], '-');
			const char* end = strrchr(names[k], '-');
			w->seq = (uint32_t) atoi(names[k]);
			size_t nl = dash && end > dash ? (size_t) (end - dash - 1) : 0;
			if (nl >= sizeof w->name) nl = sizeof w->name - 1;
			if (nl) memcpy(w->name, dash + 1, nl);
			w->name[nl] = 0;
			w->has_prev = k > 1;
			rc = window(&pv, &cu, wp, wc, w, &tr, err);
		}
		if (!rc) {
			uint8_t* sw = wp;
			wp = wc;
			wc = sw;
			dm_buf_free(&pv);
			pv = cu;
			cu.p = NULL;
			cu.n = cu.cap = 0;
		}
		else
			dm_buf_free(&cu);
	}
	if (rc) goto done;

	uint64_t total_acc = rd64(&pv, DM_INSTR_TICK), total_samp = rd64(&pv, DM_INSTR_HEAD);
	uint64_t hist[32] = {0}, cold = 0;
	uint32_t distinct = 0;
	int rok = 1;
	reuse(&tr, hist, 32, &cold, &distinct, &rok);
	if (!rok) {
		rc = dm_err_set(err, DM_ENOMEM, "m13 simulate: out of memory for reuse distances");
		goto done;
	}
	int med = median_bucket(hist, 32);

	dm_sim_page* pg = NULL;
	uint32_t npages = 0;
	dm_sim_costs costs;
	dm_sim_row* rows = NULL;
	uint32_t* rowk = NULL;
	size_t nrow = 0;
	if (classes && report) {
		rc = load_classes(classes, &pg, &npages, err);
		for (size_t i = 0; !rc && i < tr.n; i++)
			if (tr.a[i].page >= npages)
				rc = dm_err_set(
					err, DM_EINVAL, "m13 simulate: trace page %u outside the classes", tr.a[i].page
				);
		if (!rc) rc = load_costs(report, base_ns, &costs, err);
		nrow = 4 * 13;
		rows = calloc(nrow, sizeof *rows);
		rowk = calloc(nrow, sizeof *rowk);
		if (!rc && (!rows || !rowk)) rc = dm_err_set(err, DM_ENOMEM, "m13 simulate: out of memory");
		static const unsigned FL[4] = {
			0, DM_SIM_WRITE_NATIVE, DM_SIM_DIRECT, DM_SIM_DIRECT | DM_SIM_WRITE_NATIVE
		};
		size_t r = 0;
		for (size_t f = 0; !rc && f < 4; f++) {
			uint64_t fr = ((uint64_t) distinct * FRAC_K[f] + 63) / 64;
			uint32_t frames = fr ? (uint32_t) fr : 1;
			for (int repl = DM_SIM_LRU; !rc && repl <= DM_SIM_BELADY; repl++)
				for (int q = 0; !rc && q < 4; q++, r++) {
					rc = dm_m13sim_policy(
						tr.a, tr.n, pg, npages, repl, FL[q], frames, &costs, &rows[r]
					);
					rowk[r] = FRAC_K[f];
				}
			if (!rc) {
				rc = dm_m13sim_policy(
					tr.a, tr.n, pg, npages, DM_SIM_REGION, 0, frames, &costs, &rows[r]
				);
				rowk[r++] = FRAC_K[f];
			}
		}
		if (!rc) nrow = r;
	}

	cJSON *root = cJSON_CreateObject(), *wj = cJSON_CreateArray(), *sum = cJSON_CreateObject();
	cJSON_AddBoolToObject(root, "simulated", 1);
	cJSON_AddNumberToObject(root, "version", DM_M13SIM_VERSION);
	cJSON_AddNumberToObject(root, "workload", (double) workload);
	cJSON_AddNumberToObject(root, "sample_every", DM_INSTR_SAMPLE_EVERY);
	cJSON_AddNumberToObject(root, "boundaries", (double) nf);
	cJSON_AddNumberToObject(root, "accesses", (double) total_acc);
	cJSON_AddNumberToObject(root, "samples", (double) total_samp);
	cJSON_AddItemToObject(root, "windows", wj);
	for (size_t k = 0; k < nw; k++) {
		sim_win* w = &wins[k];
		cJSON* o = cJSON_CreateObject();
		cJSON_AddNumberToObject(o, "seq", w->seq);
		cJSON_AddStringToObject(o, "name", w->name);
		cJSON_AddNumberToObject(o, "accesses", (double) w->accesses);
		cJSON_AddNumberToObject(o, "samples", (double) w->samples);
		cJSON_AddNumberToObject(o, "lost_samples", (double) w->lost);
		cJSON_AddNumberToObject(o, "pages_touched", (double) w->touched);
		if (w->has_prev) {
			cJSON_AddNumberToObject(o, "pages_entering", (double) w->entering);
			cJSON_AddNumberToObject(o, "pages_leaving", (double) w->leaving);
		}
		else {
			cJSON_AddNullToObject(o, "pages_entering");
			cJSON_AddNullToObject(o, "pages_leaving");
		}
		cJSON_AddNumberToObject(o, "pages_written", (double) w->written);
		cJSON_AddNumberToObject(o, "max_page_writes", (double) w->max_writes);
		cJSON_AddNumberToObject(o, "burst_pages", (double) w->bursts);
		cJSON_AddNumberToObject(o, "sites_active", (double) w->sites);
		cJSON_AddNumberToObject(o, "top8_site_share", w->top8);
		cJSON_AddItemToArray(wj, o);
	}
	cJSON* tj = cJSON_AddObjectToObject(root, "trace");
	cJSON_AddNumberToObject(tj, "samples", (double) tr.n);
	cJSON_AddNumberToObject(tj, "distinct_pages", distinct);
	unsigned lossy = 0;
	for (size_t k = 0; k < nw; k++) lossy += wins[k].lost != 0;
	cJSON_AddNumberToObject(tj, "windows_with_loss", lossy);
	cJSON* rj = cJSON_AddObjectToObject(root, "reuse");
	cJSON_AddNumberToObject(rj, "cold", (double) cold);
	cJSON* hj = cJSON_AddArrayToObject(rj, "log2_buckets");
	for (int i = 0; i < 32; i++) cJSON_AddItemToArray(hj, cJSON_CreateNumber((double) hist[i]));

	cJSON_AddBoolToObject(sum, "simulated", 1);
	cJSON_AddNumberToObject(sum, "sample_every", DM_INSTR_SAMPLE_EVERY);
	cJSON_AddNumberToObject(sum, "accesses", (double) total_acc);
	cJSON_AddNumberToObject(sum, "samples", (double) total_samp);
	cJSON_AddNumberToObject(sum, "trace_samples", (double) tr.n);
	cJSON_AddNumberToObject(sum, "distinct_pages", distinct);
	if (med >= 0)
		cJSON_AddNumberToObject(sum, "reuse_median_log2", med);
	else
		cJSON_AddNullToObject(sum, "reuse_median_log2");
	if (classes && report && !rc) {
		cJSON* cj = cJSON_AddObjectToObject(root, "costs");
		cJSON_AddStringToObject(cj, "from", report);
		cJSON_AddStringToObject(
			cj, "source",
			"M13 report get_ns_median and full_decode_ns_median (cited, not re-measured)"
		);
		cJSON_AddNumberToObject(cj, "native_ns", costs.native_ns);
		cJSON_AddNumberToObject(cj, "direct_ns", costs.direct_ns);
		cJSON_AddNumberToObject(cj, "base_ns", costs.base_ns);
		cJSON_AddNumberToObject(cj, "access_scale", costs.access_scale);
		cJSON* dj = cJSON_AddObjectToObject(cj, "decode_ns");
		for (int p = 0; p < DM_NPRED; p++)
			cJSON_AddNumberToObject(dj, PRED_NAME[p], costs.decode_ns[p]);
		cJSON* pj = cJSON_AddArrayToObject(root, "policies");
		for (size_t r = 0; r < nrow; r++) cJSON_AddItemToArray(pj, row_json(&rows[r], rowk[r]));
		cJSON* bj = cJSON_AddObjectToObject(sum, "best");
		cJSON* bu = cJSON_AddObjectToObject(sum, "best_upper");
		for (int b = 0; b < 3; b++) {
			long idx = dm_m13sim_pick(rows, nrow, BUDGET[b]);
			if (idx < 0)
				cJSON_AddNullToObject(bj, BUDGET_KEY[b]);
			else
				cJSON_AddItemToObject(bj, BUDGET_KEY[b], row_json(&rows[idx], rowk[idx]));
			idx = dm_m13sim_pick_upper(rows, nrow, BUDGET[b]);
			if (idx < 0)
				cJSON_AddNullToObject(bu, BUDGET_KEY[b]);
			else
				cJSON_AddItemToObject(bu, BUDGET_KEY[b], row_json(&rows[idx], rowk[idx]));
		}
		cJSON_AddStringToObject(sum, "costs_from", report);
	}
	else {
		cJSON_AddStringToObject(sum, "policies", "not run: no class table or report given");
	}
	cJSON_AddItemToObject(root, "summary", sum);

	char* s = cJSON_PrintUnformatted(root);
	snprintf(outdir, sizeof outdir, "%s/m13/sim", keep);
	snprintf(out, sizeof out, "%s/%llu.json", outdir, (unsigned long long) workload);
	if (!s)
		rc = dm_err_set(err, DM_ENOMEM, "m13 simulate: out of memory");
	else if (!rc)
		rc = dm_mkdir_p(outdir, err) || dm_write_file(out, s, strlen(s), err);
	free(s);
	cJSON_Delete(root);
	free(pg);
	free(rows);
	free(rowk);

	dm_buf_free(&pv);
	dm_buf_free(&cu);
	free(tr.a);
	free(wins);
	free(wp);
	free(wc);
done:
	for (size_t i = 0; names && i < nf; i++) free(names[i]);
	free(names);
	return rc;
}

static int64_t mtime_of(const char* p) {
	struct stat st;
	return stat(p, &st) ? -1 : (int64_t) st.st_mtime;
}

// the version a written simulation carries, -1 when unreadable
static int sim_version(const char* p) {
	dm_buf b = {0};
	if (dm_read_file(p, &b, 64u << 20, NULL) != DM_OK) return -1;
	cJSON* j = b.p ? cJSON_ParseWithLength((const char*) b.p, b.n) : NULL;
	dm_buf_free(&b);
	const cJSON* v = cJSON_GetObjectItemCaseSensitive(j, "version");
	int out = cJSON_IsNumber(v) ? v->valueint : -1;
	cJSON_Delete(j);
	return out;
}

int dm_m13sim_refresh(
	const char* keep, const char* report, int* ran, int* skipped, int* failed, dm_error* err
) {
	(void) err;
	*ran = *skipped = *failed = 0;
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s/m13/counters", keep);
	struct dirent** ls = NULL;
	int k = scandir(dir, &ls, NULL, alphasort);
	if (k < 0) return DM_OK;
	for (int i = 0; i < k; i++) {
		const char* d = ls[i]->d_name;
		char* end = NULL;
		unsigned long long w = d[0] == 'w' ? strtoull(d + 1, &end, 10) : 0;
		int ok = d[0] == 'w' && end && end != d + 1 && !*end;
		char cdir[PATH_MAX], cls[PATH_MAX], out[PATH_MAX];
		snprintf(cdir, sizeof cdir, "%s/%s", dir, d);
		snprintf(cls, sizeof cls, "%s/m13/classes/w%llu.bin", keep, w);
		snprintf(out, sizeof out, "%s/m13/sim/%llu.json", keep, w);
		free(ls[i]);
		if (!ok) continue;
		char** names = NULL;
		size_t nf = 0;
		dm_error e;
		int rc = counter_names(cdir, &names, &nf, &e);
		for (size_t q = 0; names && q < nf; q++) free(names[q]);
		free(names);
		if (rc || nf < 2) {
			(*skipped)++;
			continue;
		}
		int64_t to = mtime_of(out), tc = mtime_of(cdir), tk = mtime_of(cls);
		// a simulation written by an older version (v1 overstated overhead) runs again
		if (to >= 0 && to >= tc && to >= tk && sim_version(out) == (int) DM_M13SIM_VERSION)
			continue;
		const char* cp = tk >= 0 && report ? cls : NULL;
		if (dm_m13sim_workload(keep, w, cp, cp ? report : NULL, 0, &e)) {
			(*failed)++;
			dm_log(DM_LOG_WARN, "m13 simulate w%llu: %s", w, e.msg);
		}
		else {
			(*ran)++;
		}
	}
	free(ls);
	return DM_OK;
}

int dm_m13_simulate_main(int argc, char** argv) {
	if (argc < 3 || strcmp(argv[1], "simulate")) {
		fprintf(
			stderr,
			"usage: derived m13 simulate <workload> [--classes F --report F] [--base-ns NS]\n"
		);
		return 1;
	}
	if (!strcmp(argv[2], "all")) {
		const char* rp = argc == 5 && !strcmp(argv[3], "--report") ? argv[4] : NULL;
		if (!rp) {
			fprintf(stderr, "usage: derived m13 simulate all --report F\n");
			return 1;
		}
		char kp[PATH_MAX];
		dm_path(kp, sizeof kp, "keep");
		int ran, skipped, failed;
		dm_error ae;
		dm_m13sim_refresh(kp, rp, &ran, &skipped, &failed, &ae);
		printf(
			"m13 simulate: %d simulated, %d under two boundaries, %d failed\n", ran, skipped, failed
		);
		return failed ? 1 : 0;
	}
	char* end = NULL;
	unsigned long long wid = strtoull(argv[2], &end, 10);
	if (!end || *end || end == argv[2]) {
		fprintf(stderr, "m13 simulate: workload must be a number\n");
		return 1;
	}
	const char *classes = NULL, *report = NULL;
	double base = 0;
	for (int i = 3; i < argc; i++) {
		if (i + 1 < argc && !strcmp(argv[i], "--classes"))
			classes = argv[++i];
		else if (i + 1 < argc && !strcmp(argv[i], "--report"))
			report = argv[++i];
		else if (i + 1 < argc && !strcmp(argv[i], "--base-ns"))
			base = atof(argv[++i]);
		else {
			fprintf(stderr, "m13 simulate: unknown argument %s\n", argv[i]);
			return 1;
		}
	}
	if (classes && !report) {
		fprintf(stderr, "m13 simulate: --classes needs --report for the costs\n");
		return 1;
	}
	char keep[PATH_MAX];
	dm_path(keep, sizeof keep, "keep");
	dm_error e;
	if (dm_m13sim_workload(keep, wid, classes, report, base, &e)) {
		fprintf(stderr, "m13 simulate failed: %s\n", e.msg);
		return 1;
	}
	printf("m13 simulate: wrote %s/m13/sim/%llu.json\n", keep, wid);
	return 0;
}
