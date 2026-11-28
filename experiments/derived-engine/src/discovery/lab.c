#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../vendor/cjson/cJSON.h"
#include "lab.h"
#include "log.h"
#include "util.h"

// #region helpers

static const char* NAMES[LAB_NARCH] = {
	"random",
	"affine",
	"gradient",
	"relocated-heap",
	"alloc-tiny",
	"alloc-dlmalloc",
	"records",
	"composed",
	"prng",
	"mutating-graph",
	"planar",
	"delta-of-delta",
	"xor-lags",
	"par-plus-d",
	"avg-2d",
	"par-gradient",
	"module-plus-parent",
};

const char* dm_lab_name(int arch) {
	return arch >= 0 && arch < LAB_NARCH ? NAMES[arch] : "?";
}

static uint32_t r32(dm_rng* r) {
	return (uint32_t) (dm_rng_next(r) >> 32);
}

static uint32_t below(dm_rng* r, uint32_t n) {
	return dm_rng_below(r, n);
}

static void put32(uint8_t* p, size_t word, uint32_t v) {
	memcpy(p + word * 4, &v, 4);
}

static uint32_t get32(const uint8_t* p, size_t word) {
	uint32_t v;
	memcpy(&v, p + word * 4, 4);
	return v;
}

static void put64(uint8_t* p, size_t at, uint64_t v) {
	memcpy(p + at, &v, 8);
}

// constants that belong to the lab, not to a sample
static uint32_t lab_const(uint64_t lab_seed, int arch) {
	dm_rng r;
	dm_rng_seed(&r, lab_seed * 7919 + (uint64_t) arch * 104729 + 17);
	return r32(&r);
}

static uint32_t reloc_delta(uint64_t lab_seed) {
	return 0x00B15000u + 8u * (lab_const(lab_seed, LAB_P_PARADD) % 97u);
}

int dm_lab_planted_text(int arch, uint64_t lab_seed, char* out, size_t n) {
	const char* t = NULL;
	char buf[96];
	switch (arch) {
		case LAB_P_PLANAR: t = "w1 x4 x256 + x260 -"; break;
		case LAB_P_DDELTA: t = "w4 x1 x1 + x2 -"; break;
		case LAB_P_XOR: t = "w4 x2 x5 ^"; break;
		case LAB_P_PARADD:
			snprintf(buf, sizeof buf, "w4 p k%u +", reloc_delta(lab_seed));
			t = buf;
			break;
		case LAB_P_AVG2D: t = "w1 C S avg"; break;
		case LAB_P_PARGRAD: t = "w1 p x1 + p-1 -"; break;
		case LAB_P_MODPAR: t = "w4 m p +"; break;
		default: return DM_EINVAL;
	}
	return snprintf(out, n, "%s", t) < (int) n ? DM_OK : DM_ELIMIT;
}

// #endregion

// #region generators

typedef struct gen {
	uint8_t reg[2 * DM_PAGE]; // the left page then the page
	uint8_t par[DM_PAGE];
	uint8_t mod[DM_PAGE];
	int has_parent, has_module;
	uint16_t lag_c, lag_s;
	dm_lab_truth* t;
} gen;

static void fill_random(dm_rng* r, uint8_t* p, size_t n) {
	for (size_t i = 0; i < n; i++) p[i] = (uint8_t) (dm_rng_next(r) >> 40);
}

static void g_random(dm_rng* r, gen* g) {
	fill_random(r, g->reg, sizeof g->reg);
}

static void g_affine(dm_rng* r, gen* g) {
	uint32_t a = r32(r), b = 1 + below(r, 1000);
	for (size_t i = 0; i < 2048; i++) put32(g->reg, i, a + b * (uint32_t) i);
	snprintf(g->t->program, sizeof g->t->program, "w4 x1 k%u +", b);
	snprintf(g->t->params, sizeof g->t->params, "a=%u b=%u", a, b);
}

static void plane(dm_rng* r, uint8_t* reg, size_t n, int S, uint32_t A, uint32_t B) {
	for (size_t i = 0; i < n; i++) {
		int e = (int) below(r, 4) - 1;
		reg[i] = (uint8_t) (A * (uint32_t) (i / (size_t) S) + B * (uint32_t) (i % (size_t) S) +
							(uint32_t) (e > 1 ? 0 : e));
	}
}

static void g_gradient(dm_rng* r, gen* g, uint32_t idx) {
	static const int SS[4] = {64, 128, 256, 512};
	int S = SS[idx % 4];
	uint32_t A = below(r, 256), B = below(r, 256);
	plane(r, g->reg, sizeof g->reg, S, A, B);
	g->lag_c = 1;
	g->lag_s = (uint16_t) S;
	snprintf(g->t->program, sizeof g->t->program, "w1 C S + S+C -");
	snprintf(g->t->params, sizeof g->t->params, "S=%d A=%u B=%u noise=+-1", S, A, B);
}

static void g_reloc(dm_rng* r, gen* g, uint64_t seed) {
	uint32_t d = reloc_delta(seed);
	fill_random(r, g->reg, DM_PAGE);
	for (size_t j = 0; j < 1024; j++) {
		int ptr = (int) below(r, 2);
		uint32_t v = ptr ? 0x10000000u + (r32(r) & 0xFFFFF) * 8u : below(r, 1000);
		put32(g->par, j, v);
		put32(g->reg + DM_PAGE, j, ptr ? v + d : v);
	}
	g->has_parent = 1;
	snprintf(g->t->program, sizeof g->t->program, "w4 p k%u +", d);
	snprintf(g->t->params, sizeof g->t->params, "delta=%u pointer words only (about half)", d);
}

static void g_alloc_tiny(dm_rng* r, gen* g) {
	size_t off = 0, nblk = 0;
	while (off + 16 < sizeof g->reg) {
		uint32_t size = 16 * (1 + below(r, 32));
		int used = (int) below(r, 3) != 0;
		put32(g->reg + off, 0, size);
		put32(g->reg + off, 1, 0x20000000u + (uint32_t) (off + 16 + size));
		put32(g->reg + off, 2, used);
		put32(g->reg + off, 3, 0);
		size_t pl = off + 16;
		for (size_t i = 0; i < size && pl + i < sizeof g->reg; i++)
			g->reg[pl + i] = used ? (uint8_t) (below(r, 3) ? 0x41 : r32(r)) : 0;
		off += 16 + size;
		nblk++;
	}
	snprintf(
		g->t->params, sizeof g->t->params, "blocks=%zu header 16 B (size, next, flags, pad)", nblk
	);
}

static void g_alloc_dl(dm_rng* r, gen* g) {
	size_t off = 0, nch = 0;
	uint64_t prev = 0;
	while (off + 32 < sizeof g->reg) {
		uint64_t size = 16 * (2 + below(r, 30));
		int used = (int) below(r, 3) != 0;
		put64(g->reg, off, prev);
		put64(g->reg, off + 8, size | (used ? 1u : 0u));
		if (!used && off + 32 < sizeof g->reg) {
			put64(g->reg, off + 16, 0x7f0000000000ull + off);
			put64(g->reg, off + 24, 0x7f0000000000ull + off + size);
		}
		else {
			for (size_t i = 16; i < size && off + i < sizeof g->reg; i++)
				g->reg[off + i] = (uint8_t) r32(r);
		}
		prev = size;
		off += size;
		nch++;
	}
	snprintf(
		g->t->params, sizeof g->t->params, "chunks=%zu boundary tags (prev_size, size|inuse)", nch
	);
}

static void records(dm_rng* r, uint8_t* p, size_t n, int R) {
	uint32_t id = r32(r) & 0xFFFF;
	uint16_t type = (uint16_t) (1 + below(r, 50));
	for (size_t o = 0; o + (size_t) R <= n; o += (size_t) R, id++) {
		uint8_t* q = p + o;
		memset(q, 0x41, (size_t) R);
		put32(q, 0, id);
		memcpy(q + 4, &type, 2);
		uint16_t fl = (uint16_t) (1u << below(r, 4));
		memcpy(q + 6, &fl, 2);
		put32(q, 2, 0x20000000u + id * 16u);
		put32(q, 3, below(r, 16));
	}
}

static void g_records(dm_rng* r, gen* g, uint32_t idx) {
	static const int RR[4] = {24, 40, 56, 72};
	int R = RR[idx % 4];
	records(r, g->reg, sizeof g->reg, R);
	g->lag_s = (uint16_t) R;
	g->lag_c = 4;
	snprintf(g->t->params, sizeof g->t->params, "R=%d id, type, flags, ptr, count, filler", R);
}

static void g_composed(dm_rng* r, gen* g) {
	uint32_t A = below(r, 256), B = below(r, 256);
	plane(r, g->reg, DM_PAGE + DM_PAGE / 2, 128, A, B);
	records(r, g->reg + DM_PAGE + DM_PAGE / 2, DM_PAGE / 2, 24);
	g->lag_c = 1;
	g->lag_s = 128;
	snprintf(
		g->t->params, sizeof g->t->params,
		"regions: [0,2048) gradient S=128 (w1 C S + S+C -); [2048,4096) records R=24"
	);
}

static void g_prng(dm_rng* r, gen* g) {
	uint64_t x = dm_rng_next(r) | 1, seed = x;
	for (size_t i = 0; i < sizeof g->reg; i += 8) {
		x ^= x << 13;
		x ^= x >> 7;
		x ^= x << 17;
		put64(g->reg, i, x);
	}
	snprintf(
		g->t->params, sizeof g->t->params, "xorshift64 (13,7,17) seed=%llu",
		(unsigned long long) seed
	);
}

static void g_mutgraph(dm_rng* r, gen* g) {
	fill_random(r, g->reg, DM_PAGE);
	for (size_t j = 0; j < 256; j++) {
		uint32_t v = r32(r), c = below(r, 1000),
				 nx = 0x30000000u + 16u * (uint32_t) ((j * 7 + 3) % 256);
		put32(g->par, j * 4, v);
		put32(g->par, j * 4 + 1, nx);
		put32(g->par, j * 4 + 2, c);
		put32(g->par, j * 4 + 3, 0);
		uint8_t* q = g->reg + DM_PAGE;
		put32(q, j * 4, below(r, 16) == 0 ? r32(r) : v + (v & 3));
		put32(q, j * 4 + 1, nx);
		put32(q, j * 4 + 2, c + 1);
		put32(q, j * 4 + 3, 0);
	}
	g->has_parent = 1;
	snprintf(
		g->t->params, sizeof g->t->params,
		"nodes of 16 B (value, next, count, pad): count+1, value+(value&3)"
	);
}

static void g_planar(dm_rng* r, gen* g) {
	uint8_t f[40], col[256];
	fill_random(r, f, sizeof f);
	fill_random(r, col, sizeof col);
	for (size_t i = 0; i < sizeof g->reg; i++) {
		int e = below(r, 8) == 0 ? (below(r, 2) ? 1 : -1) : 0;
		g->reg[i] = (uint8_t) (f[i / 256] + col[i % 256] + e);
	}
	g->lag_c = 4;
	g->lag_s = 256;
	snprintf(g->t->program, sizeof g->t->program, "w1 x4 x256 + x260 -");
	snprintf(
		g->t->params, sizeof g->t->params,
		"f(row)+g(col) with random f, g, noise 1/8 of +-1; C=4 S=256"
	);
}

static void g_ddelta(dm_rng* r, gen* g) {
	uint32_t x0 = r32(r), d = (1u << 20) + below(r, 1u << 22);
	uint32_t a = x0, b = x0 + d;
	put32(g->reg, 0, a);
	put32(g->reg, 1, b);
	for (size_t i = 2; i < 2048; i++) {
		int n = below(r, 8) == 0 ? (int) (1 + below(r, 3)) * (below(r, 2) ? 1 : -1) : 0;
		uint32_t c = 2 * b - a + (uint32_t) n;
		put32(g->reg, i, c);
		a = b;
		b = c;
	}
	snprintf(g->t->program, sizeof g->t->program, "w4 x1 x1 + x2 -");
	snprintf(
		g->t->params, sizeof g->t->params,
		"x[i] = 2x[i-1] - x[i-2] + n, n != 0 for 1/8 of words (|n| <= 3), d0=%u", d
	);
}

static void g_xor(dm_rng* r, gen* g) {
	for (size_t i = 0; i < 5; i++) put32(g->reg, i, r32(r));
	for (size_t i = 5; i < 2048; i++) {
		uint32_t v = get32(g->reg, i - 2) ^ get32(g->reg, i - 5);
		put32(g->reg, i, below(r, 8) == 0 ? r32(r) : v);
	}
	snprintf(g->t->program, sizeof g->t->program, "w4 x2 x5 ^");
	snprintf(g->t->params, sizeof g->t->params, "x[i] = x[i-2] ^ x[i-5], random word for 1/8");
}

static void g_paradd(dm_rng* r, gen* g, uint64_t seed) {
	uint32_t d = reloc_delta(seed);
	fill_random(r, g->reg, DM_PAGE);
	for (size_t j = 0; j < 1024; j++) {
		uint32_t v = r32(r);
		put32(g->par, j, v);
		put32(g->reg + DM_PAGE, j, below(r, 16) == 0 ? r32(r) : v + d);
	}
	g->has_parent = 1;
	snprintf(g->t->program, sizeof g->t->program, "w4 p k%u +", d);
	snprintf(g->t->params, sizeof g->t->params, "child = parent + %u for 15/16 of words", d);
}

static void g_avg2d(dm_rng* r, gen* g) {
	const int C = 3, S = 192;
	fill_random(r, g->reg, (size_t) S);
	for (size_t i = (size_t) S; i < sizeof g->reg; i++) {
		unsigned a = g->reg[i - (size_t) C], b = g->reg[i - (size_t) S];
		unsigned avg = (a & b) + ((a ^ b) >> 1);
		g->reg[i] = (uint8_t) (avg + (below(r, 8) == 0 ? below(r, 256) : 0));
	}
	g->lag_c = C;
	g->lag_s = S;
	snprintf(g->t->program, sizeof g->t->program, "w1 C S avg");
	snprintf(
		g->t->params, sizeof g->t->params,
		"x[i] = avg(x[i-3], x[i-192]) + e, e random for 1/8; C=3 S=192"
	);
}

static void g_pargrad(dm_rng* r, gen* g) {
	fill_random(r, g->reg, DM_PAGE);
	fill_random(r, g->par, DM_PAGE);
	uint8_t D = (uint8_t) r32(r);
	for (size_t i = 0; i < DM_PAGE; i++) {
		if (below(r, 4) == 0) D = (uint8_t) (D + (below(r, 2) ? 1 : -1));
		g->reg[DM_PAGE + i] = (uint8_t) (g->par[i] + D);
	}
	g->has_parent = 1;
	snprintf(g->t->program, sizeof g->t->program, "w1 p x1 + p-1 -");
	snprintf(
		g->t->params, sizeof g->t->params, "child - parent is a random walk (+-1 for 1/4 of bytes)"
	);
}

static void g_modpar(dm_rng* r, gen* g) {
	fill_random(r, g->reg, DM_PAGE);
	fill_random(r, g->mod, DM_PAGE);
	fill_random(r, g->par, DM_PAGE);
	for (size_t j = 0; j < 1024; j++)
		put32(
			g->reg + DM_PAGE, j, below(r, 16) == 0 ? r32(r) : get32(g->mod, j) + get32(g->par, j)
		);
	g->has_parent = 1;
	g->has_module = 1;
	snprintf(g->t->program, sizeof g->t->program, "w4 m p +");
	snprintf(g->t->params, sizeof g->t->params, "child = module image + parent for 15/16 of words");
}

int dm_lab_gen(int arch, uint64_t lab_seed, uint32_t idx, dm_sample* out, dm_lab_truth* truth) {
	if (arch < 0 || arch >= LAB_NARCH || !out) return DM_EINVAL;
	dm_rng r;
	dm_rng_seed(&r, lab_seed * 1000003u + (uint64_t) arch * 7919u + (uint64_t) idx * 104729u + 1);
	dm_lab_truth tt;
	if (!truth) truth = &tt;
	memset(truth, 0, sizeof *truth);
	truth->arch = arch;
	snprintf(truth->name, sizeof truth->name, "%s", NAMES[arch]);
	gen* g = calloc(1, sizeof *g);
	if (!g) return DM_ENOMEM;
	g->t = truth;
	switch (arch) {
		case LAB_RANDOM: g_random(&r, g); break;
		case LAB_AFFINE: g_affine(&r, g); break;
		case LAB_GRADIENT: g_gradient(&r, g, idx); break;
		case LAB_RELOC: g_reloc(&r, g, lab_seed); break;
		case LAB_ALLOC_TINY: g_alloc_tiny(&r, g); break;
		case LAB_ALLOC_DL: g_alloc_dl(&r, g); break;
		case LAB_RECORDS: g_records(&r, g, idx); break;
		case LAB_COMPOSED: g_composed(&r, g); break;
		case LAB_PRNG: g_prng(&r, g); break;
		case LAB_MUTGRAPH: g_mutgraph(&r, g); break;
		case LAB_P_PLANAR: g_planar(&r, g); break;
		case LAB_P_DDELTA: g_ddelta(&r, g); break;
		case LAB_P_XOR: g_xor(&r, g); break;
		case LAB_P_PARADD: g_paradd(&r, g, lab_seed); break;
		case LAB_P_AVG2D: g_avg2d(&r, g); break;
		case LAB_P_PARGRAD: g_pargrad(&r, g); break;
		case LAB_P_MODPAR: g_modpar(&r, g); break;
	}
	memset(out, 0, sizeof *out);
	out->bin_id = lab_seed;
	out->snap_id = idx;
	out->page = 1 + idx % 7;
	out->family = (uint32_t) arch * 8 + idx % 8;
	out->split = (uint8_t) (idx % 100 < 70 ? 0 : idx % 100 < 85 ? 1 : 2);
	out->lag_c = g->lag_c;
	out->lag_s = g->lag_s;
	out->has_parent = (uint8_t) g->has_parent;
	out->has_module = (uint8_t) g->has_module;
	memcpy(out->left, g->reg, DM_PAGE);
	memcpy(out->cur, g->reg + DM_PAGE, DM_PAGE);
	if (g->has_parent) memcpy(out->parent, g->par, DM_PAGE);
	if (g->has_module) memcpy(out->module, g->mod, DM_PAGE);
	int bp;
	out->best_cost = (uint16_t) dm_lab_base_cost(out, &bp);
	out->best = (uint8_t) bp;
	free(g);
	return DM_OK;
}

int dm_lab_base_cost(const dm_sample* s, int* best_pred) {
	static const int P[] = {DM_P_ZERO,   DM_P_CONST,   DM_P_MODULE,  DM_P_TEMPORAL,
							DM_P_TDELTA, DM_P_STRIDE1, DM_P_STRIDEC, DM_P_UP,
							DM_P_MED,    DM_P_W32,     DM_P_W64,     DM_P_ZSTD1};
	dm_codec_ctx c;
	memset(&c, 0, sizeof c);
	c.left = s->left;
	c.parent = s->has_parent ? s->parent : NULL;
	c.module = s->has_module ? s->module : NULL;
	c.lag_c = s->lag_c;
	c.lag_s = s->lag_s;
	c.page = s->page;
	int best = DM_PAGE + 4, bp = DM_P_RAW;
	for (size_t i = 0; i < sizeof P / sizeof P[0]; i++) {
		int cost = dm_codec_cost(P[i], s->cur, &c);
		if (cost < best) {
			best = cost;
			bp = P[i];
		}
	}
	if (best_pred) *best_pred = bp;
	return best;
}

// #endregion

// #region the run

void dm_lab_cfg_defaults(dm_lab_cfg* c) {
	memset(c, 0, sizeof *c);
	c->seed = 1;
	c->per_arch = 500;
	c->threshold = 2048;
	c->duration_s = 1200;
	c->check_every_s = 10;
	c->use_gpu = 1;
	c->nthreads = 4;
	dm_search_cfg_defaults(&c->search);
	c->search.probe = 64;
	c->search.prefilter = 24;
	c->search.promote_pages = 30;
	c->search.promote_families = 3;
}

static double now_s(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double) ts.tv_sec + (double) ts.tv_nsec * 1e-9;
}

#define OPT 24 // train samples per planted operator the observer measures
#define OPV 48 // validation samples per planted operator

typedef struct obs {
	dm_sample *opT, *opV; // LAB_NPLANTED * OPT, LAB_NPLANTED * OPV
	size_t nT[LAB_NPLANTED], nV[LAB_NPLANTED];
	dm_dsl planted[LAB_NPLANTED];
	uint32_t pT[LAB_NPLANTED], pV[LAB_NPLANTED];
	uint32_t bestT[LAB_NPLANTED];
	dm_dsl best[LAB_NPLANTED];
} obs;

static uint32_t total_bytes(const uint32_t* bits, size_t n) {
	uint32_t t = 0;
	for (size_t i = 0; i < n; i++)
		t += bits[i] == UINT32_MAX ? 1u << 16 : (uint32_t) dm_dsl_bytes(bits[i]);
	return t;
}

static int same_prediction(const dm_dsl* a, const dm_dsl* b, const dm_sample* s, size_t n) {
	if (a->w != b->w) return 0;
	uint64_t pa[DM_PAGE], pb[DM_PAGE];
	for (size_t i = 0; i < n; i++) {
		dm_dsl_ctx c;
		dm_dsl_ctx_of(&s[i], &c);
		dm_dsl_predict(a, &c, s[i].cur, pa);
		dm_dsl_predict(b, &c, s[i].cur, pb);
		if (memcmp(pa, pb, sizeof(uint64_t) * ((size_t) DM_PAGE / a->w))) return 0;
	}
	return 1;
}

static void look(
	const dm_lab_cfg* cfg, obs* o, dm_dsl* progs, size_t nf, double t, dm_lab_report* rep
) {
	size_t nT = 0;
	for (int k = 0; k < LAB_NPLANTED; k++) nT += o->nT[k];
	uint32_t* bits = malloc(nf * nT * sizeof *bits);
	if (!bits) return;
	dm_screen_cpu(DM_PATH_AUTO, cfg->nthreads, progs, nf, o->opT, nT, bits);
	for (size_t i = 0; i < nf; i++) {
		size_t at = 0;
		for (int k = 0; k < LAB_NPLANTED; k++) {
			uint32_t tot = total_bytes(bits + i * nT + at, o->nT[k]);
			at += o->nT[k];
			dm_lab_op* op = &rep->op[k];
			if (tot < o->bestT[k]) {
				o->bestT[k] = tot;
				o->best[k] = progs[i];
			}
			if (op->status == 2 || tot > o->pT[k]) continue;
			size_t off = 0;
			for (int q = 0; q < k; q++) off += o->nT[q];
			if (same_prediction(
					&progs[i], &o->planted[k], o->opT + off, o->nT[k] < 4 ? o->nT[k] : 4
				)) {
				op->status = 2;
				op->recovered_s = t;
				if (op->better_s < 0) op->better_s = t;
				continue;
			}
			if (op->status == 0) {
				size_t voff = 0;
				for (int q = 0; q < k; q++) voff += o->nV[q];
				uint32_t vb[OPV];
				dm_screen_cpu(DM_PATH_AUTO, 1, &progs[i], 1, o->opV + voff, o->nV[k], vb);
				if (total_bytes(vb, o->nV[k]) <= o->pV[k]) {
					op->status = 1;
					op->better_s = t;
					dm_dsl_print(&progs[i], op->best, sizeof op->best);
				}
			}
		}
	}
	free(bits);
}

int dm_lab_run(const dm_lab_cfg* cfg, dm_lab_report* rep, dm_error* err) {
	memset(rep, 0, sizeof *rep);
	int rc = dm_mkdir_p(cfg->dir, err);
	if (rc) return rc;
	size_t cap = (size_t) LAB_NARCH * (size_t) cfg->per_arch;
	dm_sample *pool = calloc(cap, sizeof *pool), *s = calloc(1, sizeof *s);
	if (!pool || !s) return dm_err_set(err, DM_ENOMEM, "lab pool");
	size_t np = 0;
	for (int a = 0; a < LAB_NARCH; a++) {
		uint32_t kept = 0;
		for (uint32_t j = 0; kept < (uint32_t) cfg->per_arch && j < 20u * (uint32_t) cfg->per_arch;
			 j++) {
			dm_lab_gen(a, cfg->seed, j, s, NULL);
			rep->attempts[a]++;
			if (s->best_cost <= cfg->threshold) continue;
			s->snap_id = kept;
			s->family = (uint32_t) a * 8 + kept % 8;
			s->split = (uint8_t) (kept % 100 < 70 ? 0 : kept % 100 < 85 ? 1 : 2);
			s->page = 1 + kept % 7;
			pool[np++] = *s;
			kept++;
		}
		rep->kept[a] = kept;
	}
	free(s);
	char path[1024];
	snprintf(path, sizeof path, "%s/pool.bin", cfg->dir);
	if ((rc = dm_write_file(path, pool, np * sizeof *pool, err))) return rc;

	dm_sample *train = calloc(np, sizeof *train), *val = calloc(np, sizeof *val);
	obs* o = calloc(1, sizeof *o);
	o->opT = calloc((size_t) LAB_NPLANTED * OPT, sizeof *o->opT);
	o->opV = calloc((size_t) LAB_NPLANTED * OPV, sizeof *o->opV);
	if (!train || !val || !o->opT || !o->opV) return dm_err_set(err, DM_ENOMEM, "lab arrays");
	size_t nt = 0, nv = 0, ot = 0, ov = 0;
	for (size_t i = 0; i < np; i++) {
		int arch = (int) (pool[i].family / 8);
		int k = arch - LAB_FIRST_PLANTED;
		if (pool[i].split == 0)
			train[nt++] = pool[i];
		else if (pool[i].split == 1)
			val[nv++] = pool[i];
		(void) k;
	}
	for (int k = 0; k < LAB_NPLANTED; k++) {
		for (size_t i = 0; i < nt && o->nT[k] < OPT; i++) {
			if ((int) (train[i].family / 8) == LAB_FIRST_PLANTED + k)
				o->opT[ot + o->nT[k]++] = train[i];
		}
		ot += o->nT[k];
		for (size_t i = 0; i < nv && o->nV[k] < OPV; i++) {
			if ((int) (val[i].family / 8) == LAB_FIRST_PLANTED + k)
				o->opV[ov + o->nV[k]++] = val[i];
		}
		ov += o->nV[k];
	}
	// planted programs and their cost on the observer's samples
	size_t offT = 0, offV = 0;
	for (int k = 0; k < LAB_NPLANTED; k++) {
		dm_lab_op* op = &rep->op[k];
		op->arch = LAB_FIRST_PLANTED + k;
		snprintf(op->name, sizeof op->name, "%s", NAMES[op->arch]);
		dm_lab_planted_text(op->arch, cfg->seed, op->planted, sizeof op->planted);
		if ((rc = dm_dsl_parse(op->planted, &o->planted[k], err))) return rc;
		uint32_t b[OPV];
		dm_screen_cpu(DM_PATH_AUTO, 1, &o->planted[k], 1, o->opT + offT, o->nT[k], b);
		o->pT[k] = total_bytes(b, o->nT[k]);
		dm_screen_cpu(DM_PATH_AUTO, 1, &o->planted[k], 1, o->opV + offV, o->nV[k], b);
		o->pV[k] = total_bytes(b, o->nV[k]);
		op->planted_bytes = o->pV[k];
		op->nval = (uint32_t) o->nV[k];
		op->recovered_s = op->better_s = -1;
		o->bestT[k] = UINT32_MAX;
		offT += o->nT[k];
		offV += o->nV[k];
	}

	dm_search_cfg sc = cfg->search;
	sc.seed = cfg->seed;
	sc.use_gpu = cfg->use_gpu;
	sc.nthreads = cfg->nthreads;
	snprintf(sc.ckpt_path, sizeof sc.ckpt_path, "%s/ckpt.bin", cfg->dir);
	dm_search_order_probe(train, nt, sc.probe, cfg->seed);
	dm_search* se = dm_search_new(&sc, train, nt);
	if (!se) return dm_err_set(err, DM_ENOMEM, "search");
	rep->ntrain = nt;
	rep->nval = nv;
	rep->gpu = dm_search_gpu_active(se);
	double t0 = now_s();
	dm_dsl* fresh = malloc((size_t) sc.beam * 2 * sizeof *fresh);
	while (now_s() - t0 < cfg->duration_s) {
		if (cfg->go && !cfg->go(cfg->go_u)) {
			rep->interrupted = 1;
			break;
		}
		double left = cfg->duration_s - (now_s() - t0);
		rc = dm_search_step(se, left < cfg->check_every_s ? left : cfg->check_every_s);
		if (rc) break;
		dm_cand* pop;
		size_t n = dm_search_pop(se, &pop), nf = 0;
		for (size_t i = 0; i < n; i++) {
			if (!pop[i].fresh) continue;
			pop[i].fresh = 0;
			fresh[nf++] = pop[i].d;
		}
		if (nf) look(cfg, o, fresh, nf, now_s() - t0, rep);
		if (cfg->verbose) {
			int rec = 0, bet = 0;
			for (int k = 0; k < LAB_NPLANTED; k++) {
				rec += rep->op[k].status == 2;
				bet += rep->op[k].status >= 1;
			}
			fprintf(
				stderr, "lab t=%.0fs evaluated=%llu pop=%zu recovered=%d better=%d enum_done=%d\n",
				now_s() - t0, (unsigned long long) dm_search_evaluated(se), n, rec, bet,
				dm_search_enum_done(se)
			);
		}
	}
	rep->elapsed_s = now_s() - t0;
	rep->evaluated = dm_search_evaluated(se);
	rep->page_evals = dm_search_page_evals(se);
	{
		dm_cand* pop;
		rep->npop = dm_search_pop(se, &pop);
	}
	dm_search_save(se, sc.ckpt_path, NULL);
	// the best train candidate of every operator, measured on its validation samples
	offV = 0;
	for (int k = 0; k < LAB_NPLANTED; k++) {
		dm_lab_op* op = &rep->op[k];
		if (o->bestT[k] != UINT32_MAX) {
			uint32_t vb[OPV];
			dm_screen_cpu(DM_PATH_AUTO, 1, &o->best[k], 1, o->opV + offV, o->nV[k], vb);
			op->best_bytes = total_bytes(vb, o->nV[k]);
			if (!op->best[0] || op->status == 0)
				dm_dsl_print(&o->best[k], op->best, sizeof op->best);
		}
		offV += o->nV[k];
	}
	dm_search_free(se);
	free(fresh);
	free(pool);
	free(train);
	free(val);
	free(o->opT);
	free(o->opV);
	free(o);
	return rc;
}

void dm_lab_report_print(const dm_lab_report* r, FILE* f) {
	static const char* ST[3] = {"failed", "equivalent-or-better", "recovered"};
	fprintf(
		f,
		"lab: %zu train, %zu validation samples, %.0f s search, %s, %llu programs, %llu page "
		"evaluations\n",
		r->ntrain, r->nval, r->elapsed_s, r->gpu ? "gpu" : "cpu", (unsigned long long) r->evaluated,
		(unsigned long long) r->page_evals
	);
	fprintf(
		f, "%-16s %-22s %-22s %10s %10s %9s %9s  %s\n", "operator", "planted", "status",
		"recovered", "first<=", "planted B", "best B", "best program"
	);
	for (int k = 0; k < LAB_NPLANTED; k++) {
		const dm_lab_op* op = &r->op[k];
		char a[24], b[24];
		snprintf(a, sizeof a, op->recovered_s < 0 ? "-" : "%.0fs", op->recovered_s);
		snprintf(b, sizeof b, op->better_s < 0 ? "-" : "%.0fs", op->better_s);
		fprintf(
			f, "%-16s %-22s %-22s %10s %10s %9u %9u  %s\n", op->name, op->planted, ST[op->status],
			a, b, op->planted_bytes, op->best_bytes, op->best
		);
	}
	fprintf(f, "archetype pool (kept / attempts):");
	for (int a = 0; a < LAB_NARCH; a++)
		fprintf(f, " %s=%u/%u", NAMES[a], r->kept[a], r->attempts[a]);
	fprintf(f, "\n");
}

char* dm_lab_report_json(const dm_lab_report* r, uint64_t seed, int64_t at) {
	static const char* ST[3] = {"missed", "matched", "recovered"};
	cJSON* o = cJSON_CreateObject();
	if (!o) return NULL;
	cJSON_AddNumberToObject(o, "seed", (double) seed);
	cJSON_AddNumberToObject(o, "at", (double) at);
	cJSON_AddNumberToObject(o, "elapsed_s", r->elapsed_s);
	cJSON_AddBoolToObject(o, "gpu", r->gpu);
	cJSON_AddNumberToObject(o, "train_samples", (double) r->ntrain);
	cJSON_AddNumberToObject(o, "validation_samples", (double) r->nval);
	cJSON_AddNumberToObject(o, "evaluated", (double) r->evaluated);
	cJSON_AddNumberToObject(o, "page_evals", (double) r->page_evals);
	cJSON* ops = cJSON_AddArrayToObject(o, "operators");
	for (int k = 0; k < LAB_NPLANTED; k++) {
		const dm_lab_op* op = &r->op[k];
		cJSON* x = cJSON_CreateObject();
		cJSON_AddStringToObject(x, "name", op->name);
		cJSON_AddStringToObject(x, "planted", op->planted);
		cJSON_AddStringToObject(x, "status", ST[op->status < 0 || op->status > 2 ? 0 : op->status]);
		if (op->recovered_s < 0)
			cJSON_AddNullToObject(x, "recovered_s");
		else
			cJSON_AddNumberToObject(x, "recovered_s", op->recovered_s);
		if (op->better_s < 0)
			cJSON_AddNullToObject(x, "matched_s");
		else
			cJSON_AddNumberToObject(x, "matched_s", op->better_s);
		cJSON_AddNumberToObject(x, "planted_bytes", op->planted_bytes);
		cJSON_AddNumberToObject(x, "best_bytes", op->best_bytes);
		cJSON_AddNumberToObject(x, "validation_samples", op->nval);
		cJSON_AddStringToObject(x, "best", op->best);
		cJSON_AddItemToArray(ops, x);
	}
	char* s = cJSON_PrintUnformatted(o);
	cJSON_Delete(o);
	return s;
}

// #endregion
