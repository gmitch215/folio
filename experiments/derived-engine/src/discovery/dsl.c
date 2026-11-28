#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsl.h"
#include "util.h"

// #region ops

static const struct {
	const char* name;
	int arity;
} OPS[DSL_NOP] = {
	[DSL_LAG] = {"x", 0},     [DSL_LC] = {"C", 0},     [DSL_LS] = {"S", 0},
	[DSL_LSMC] = {"S-C", 0},  [DSL_LSPC] = {"S+C", 0}, [DSL_PAR] = {"p", 0},
	[DSL_PARM] = {"p-1", 0},  [DSL_PARP] = {"p+1", 0}, [DSL_MOD] = {"m", 0},
	[DSL_CONST] = {"k", 0},   [DSL_ADD] = {"+", 2},    [DSL_SUB] = {"-", 2},
	[DSL_XOR] = {"^", 2},     [DSL_AND] = {"&", 2},    [DSL_OR] = {"|", 2},
	[DSL_SHL] = {"<<", 2},    [DSL_SHR] = {">>", 2},   [DSL_MUL] = {"*", 2},
	[DSL_MIN] = {"min", 2},   [DSL_MAX] = {"max", 2},  [DSL_AVG] = {"avg", 2},
	[DSL_MED3] = {"med3", 3}, [DSL_SEL] = {"sel", 3},
};

int dm_dsl_arity(int op) {
	return op >= 0 && op < DSL_NOP ? OPS[op].arity : -1;
}

const char* dm_dsl_opname(int op) {
	return op >= 0 && op < DSL_NOP ? OPS[op].name : "?";
}

uint64_t dm_dsl_mask(int w) {
	return w >= 8 ? ~0ull : (1ull << (8 * w)) - 1;
}

static int is_commutative(int op) {
	return op == DSL_ADD || op == DSL_XOR || op == DSL_AND || op == DSL_OR || op == DSL_MUL ||
		   op == DSL_MIN || op == DSL_MAX || op == DSL_AVG;
}

// inputs are already masked to the width; the result is too
uint64_t dm_dsl_apply(int op, uint64_t a, uint64_t b, uint64_t c, int w) {
	uint64_t m = dm_dsl_mask(w);
	unsigned sh = (unsigned) (8 * w - 1);
	switch (op) {
		case DSL_ADD: return (a + b) & m;
		case DSL_SUB: return (a - b) & m;
		case DSL_XOR: return a ^ b;
		case DSL_AND: return a & b;
		case DSL_OR: return a | b;
		case DSL_SHL: return (a << (b & sh)) & m;
		case DSL_SHR: return a >> (b & sh);
		case DSL_MUL: return (a * b) & m;
		case DSL_MIN: return a < b ? a : b;
		case DSL_MAX: return a > b ? a : b;
		case DSL_AVG: return (a & b) + ((a ^ b) >> 1);
		case DSL_MED3: {
			uint64_t lo = a < b ? a : b, hi = a < b ? b : a;
			uint64_t t = hi < c ? hi : c;
			return lo > t ? lo : t;
		}
		case DSL_SEL: return a ? b : c;
	}
	return 0;
}

// #endregion

// #region program checks

static int width_ok(int w) {
	return w == 1 || w == 2 || w == 4 || w == 8;
}

int dm_dsl_valid(const dm_dsl* p) {
	if (!p || !width_ok(p->w) || p->n < 1 || p->n > DM_DSL_MAXTOK) return 0;
	int d = 0;
	for (int i = 0; i < p->n; i++) {
		int op = p->t[i].op;
		if (op >= DSL_NOP) return 0;
		if (op == DSL_LAG && (p->t[i].arg < 1 || p->t[i].arg > DM_DSL_LAGMAX)) return 0;
		int a = OPS[op].arity;
		if (d < a) return 0;
		d = d - a + 1;
	}
	return d == 1;
}

int dm_dsl_uses_mod(const dm_dsl* p) {
	for (int i = 0; i < p->n; i++) {
		if (p->t[i].op == DSL_MOD) return 1;
	}
	return 0;
}

int dm_dsl_uses_par(const dm_dsl* p) {
	for (int i = 0; i < p->n; i++) {
		if (p->t[i].op >= DSL_PAR && p->t[i].op <= DSL_PARP) return 1;
	}
	return 0;
}

int dm_dsl_nops(const dm_dsl* p) {
	int n = 0;
	for (int i = 0; i < p->n; i++) {
		int op = p->t[i].op;
		n += 1 + (op == DSL_MUL || op == DSL_MED3 || op == DSL_SEL);
	}
	return n;
}

// #endregion

// #region canonical form

typedef struct sub {
	dm_tok t[DM_DSL_MAXTOK];
	int n;
} sub;

static int sub_cmp(const sub* a, const sub* b) {
	if (a->n != b->n) return a->n < b->n ? -1 : 1;
	for (int i = 0; i < a->n; i++) {
		if (a->t[i].op != b->t[i].op) return a->t[i].op < b->t[i].op ? -1 : 1;
		if (a->t[i].arg != b->t[i].arg) return a->t[i].arg < b->t[i].arg ? -1 : 1;
	}
	return 0;
}

static int sub_const(const sub* s) {
	return s->n == 1 && s->t[0].op == DSL_CONST;
}

static sub canon_node(const dm_dsl* p, int kid[][3], int j) {
	sub r;
	memset(&r, 0, sizeof r);
	int op = p->t[j].op, a = OPS[op].arity;
	if (a == 0) {
		r.n = 1;
		r.t[0].op = (uint8_t) op;
		r.t[0].arg = op == DSL_CONST ? p->t[j].arg & dm_dsl_mask(p->w)
					 : op == DSL_LAG ? p->t[j].arg
									 : 0;
		return r;
	}
	sub c[3];
	int allc = 1;
	for (int i = 0; i < a; i++) {
		c[i] = canon_node(p, kid, kid[j][i]);
		if (!sub_const(&c[i])) allc = 0;
	}
	if (allc) {
		uint64_t v =
			dm_dsl_apply(op, c[0].t[0].arg, c[1].t[0].arg, a > 2 ? c[2].t[0].arg : 0, p->w);
		r.n = 1;
		r.t[0].op = DSL_CONST;
		r.t[0].arg = v;
		return r;
	}
	if (op == DSL_SEL && sub_const(&c[0])) return c[0].t[0].arg ? c[1] : c[2];
	if (a == 2 && is_commutative(op) && sub_cmp(&c[0], &c[1]) > 0) {
		sub tmp = c[0];
		c[0] = c[1];
		c[1] = tmp;
	}
	for (int i = 0; i < a; i++) {
		memcpy(r.t + r.n, c[i].t, sizeof(dm_tok) * (size_t) c[i].n);
		r.n += c[i].n;
	}
	r.t[r.n].op = (uint8_t) op;
	r.t[r.n].arg = 0;
	r.n++;
	return r;
}

int dm_dsl_canon(dm_dsl* p) {
	if (!dm_dsl_valid(p)) return DM_EINVAL;
	int kid[DM_DSL_MAXTOK][3], st[DM_DSL_MAXTOK], sp = 0;
	for (int i = 0; i < p->n; i++) {
		int a = OPS[p->t[i].op].arity;
		for (int j = a - 1; j >= 0; j--) kid[i][j] = st[--sp];
		st[sp++] = i;
	}
	sub r = canon_node(p, kid, p->n - 1);
	p->n = (uint8_t) r.n;
	memset(p->t, 0, sizeof p->t);
	memcpy(p->t, r.t, sizeof(dm_tok) * (size_t) r.n);
	return DM_OK;
}

uint64_t dm_dsl_hash(const dm_dsl* p) {
	dm_dsl c = *p;
	if (dm_dsl_canon(&c)) return 0;
	uint64_t h = 0xcbf29ce484222325ull;
	h = (h ^ c.w) * 0x100000001b3ull;
	for (int i = 0; i < c.n; i++) {
		h = (h ^ c.t[i].op) * 0x100000001b3ull;
		for (int b = 0; b < 8; b++) h = (h ^ ((c.t[i].arg >> (8 * b)) & 0xff)) * 0x100000001b3ull;
	}
	return h ? h : 1;
}

// #endregion

// #region text form

int dm_dsl_print(const dm_dsl* p, char* out, size_t n) {
	size_t o = 0;
	int r = snprintf(out, n, "w%d", p->w);
	if (r < 0 || (size_t) r >= n) return DM_ELIMIT;
	o = (size_t) r;
	for (int i = 0; i < p->n; i++) {
		int op = p->t[i].op;
		if (op >= DSL_NOP) return DM_EINVAL;
		if (op == DSL_LAG)
			r = snprintf(out + o, n - o, " x%llu", (unsigned long long) p->t[i].arg);
		else if (op == DSL_CONST)
			r = snprintf(out + o, n - o, " k%llu", (unsigned long long) p->t[i].arg);
		else
			r = snprintf(out + o, n - o, " %s", OPS[op].name);
		if (r < 0 || (size_t) r >= n - o) return DM_ELIMIT;
		o += (size_t) r;
	}
	return DM_OK;
}

static int parse_num(const char* s, uint64_t* v) {
	if (!*s) return 0;
	char* e;
	errno = 0;
	unsigned long long x = strtoull(s, &e, 0);
	if (errno || *e || *s == '-') return 0;
	*v = x;
	return 1;
}

int dm_dsl_parse(const char* s, dm_dsl* p, dm_error* err) {
	char buf[512];
	if (!s || strlen(s) >= sizeof buf) return dm_err_set(err, DM_EINVAL, "dsl: text too long");
	memcpy(buf, s, strlen(s) + 1);
	memset(p, 0, sizeof *p);
	char *sv = NULL, *tok = strtok_r(buf, " \t\n", &sv);
	if (!tok || tok[0] != 'w' || !tok[1] || tok[2] ||
		!(tok[1] == '1' || tok[1] == '2' || tok[1] == '4' || tok[1] == '8'))
		return dm_err_set(err, DM_EINVAL, "dsl: expected width w1, w2, w4 or w8");
	p->w = (uint8_t) (tok[1] - '0');
	while ((tok = strtok_r(NULL, " \t\n", &sv))) {
		if (p->n >= DM_DSL_MAXTOK) return dm_err_set(err, DM_EINVAL, "dsl: more than 12 tokens");
		dm_tok* t = &p->t[p->n];
		uint64_t v;
		if (tok[0] == 'x' && parse_num(tok + 1, &v)) {
			t->op = DSL_LAG;
			t->arg = v;
		}
		else if (tok[0] == 'k' && parse_num(tok + 1, &v)) {
			t->op = DSL_CONST;
			t->arg = v;
		}
		else {
			int found = -1;
			for (int i = 0; i < DSL_NOP; i++) {
				if (i != DSL_LAG && i != DSL_CONST && strcmp(tok, OPS[i].name) == 0) found = i;
			}
			if (found < 0) return dm_err_set(err, DM_EINVAL, "dsl: unknown token '%.16s'", tok);
			t->op = (uint8_t) found;
		}
		p->n++;
	}
	if (!dm_dsl_valid(p)) return dm_err_set(err, DM_EINVAL, "dsl: not a valid postfix program");
	return DM_OK;
}

// #endregion

// #region compact encoding

static int wcode(int w) {
	return w == 1 ? 0 : w == 2 ? 1 : w == 4 ? 2 : 3;
}

int dm_dsl_encode(const dm_dsl* p, uint8_t* out, size_t cap, size_t* structure, size_t* theta) {
	if (!dm_dsl_valid(p)) return DM_EINVAL;
	size_t o = 0;
	if (cap < 1u + p->n) return DM_ELIMIT;
	out[o++] = (uint8_t) (wcode(p->w) << 4 | p->n);
	for (int i = 0; i < p->n; i++) out[o++] = p->t[i].op;
	size_t st = o;
	for (int i = 0; i < p->n; i++) {
		if (p->t[i].op != DSL_LAG && p->t[i].op != DSL_CONST) continue;
		uint64_t v = p->t[i].arg;
		do {
			if (o >= cap) return DM_ELIMIT;
			out[o++] = (uint8_t) ((v & 0x7f) | (v > 0x7f ? 0x80 : 0));
			v >>= 7;
		} while (v);
	}
	if (structure) *structure = st;
	if (theta) *theta = o - st;
	return (int) o;
}

int dm_dsl_decode(const uint8_t* buf, size_t n, dm_dsl* p) {
	memset(p, 0, sizeof *p);
	if (n < 1) return DM_EINVAL;
	int cnt = buf[0] & 15;
	if (buf[0] >> 6 || cnt < 1 || cnt > DM_DSL_MAXTOK || n < 1u + (size_t) cnt) return DM_EINVAL;
	p->w = (uint8_t) (1 << ((buf[0] >> 4) & 3));
	p->n = (uint8_t) cnt;
	size_t o = 1;
	for (int i = 0; i < cnt; i++) {
		if (buf[o] >= DSL_NOP) return DM_EINVAL;
		p->t[i].op = buf[o++];
	}
	for (int i = 0; i < cnt; i++) {
		if (p->t[i].op != DSL_LAG && p->t[i].op != DSL_CONST) continue;
		uint64_t v = 0;
		int sh = 0;
		for (;;) {
			if (o >= n || sh > 63) return DM_EINVAL;
			uint8_t b = buf[o++];
			v |= (uint64_t) (b & 0x7f) << sh;
			sh += 7;
			if (!(b & 0x80)) break;
		}
		p->t[i].arg = v;
	}
	if (o != n || !dm_dsl_valid(p)) return DM_EINVAL;
	return DM_OK;
}

// #endregion

// #region random programs

void dm_dsl_random_leaf(dm_rng* r, int w, int lag_cap, dm_tok* out) {
	static const uint64_t K[] = {1, 2, 3, 4, 5, 7, 8, 15, 16, 31, 32, 63, 64, 127, 128, 255};
	uint32_t x = dm_rng_below(r, 100);
	memset(out, 0, sizeof *out);
	if (lag_cap > DM_DSL_LAGMAX) lag_cap = DM_DSL_LAGMAX;
	if (lag_cap < 1) lag_cap = 1;
	if (x < 50) {
		out->op = DSL_LAG;
		out->arg = 1 + dm_rng_below(r, (uint32_t) lag_cap);
	}
	else if (x < 70) {
		out->op = (uint8_t) (DSL_LC + (x - 50) / 5);
	}
	else if (x < 86) {
		out->op = (uint8_t) (DSL_PAR + (x - 70) / 4);
	}
	else {
		out->op = DSL_CONST;
		uint32_t y = dm_rng_below(r, 4);
		uint64_t v = y < 3 ? K[dm_rng_below(r, 16)] : dm_rng_next(r) & 0xffff;
		if (dm_rng_below(r, 4) == 0) v = -v;
		out->arg = v & dm_dsl_mask(w);
	}
}

static int gen_rec(dm_rng* r, int w, int budget, int lag_cap, dm_tok* out) {
	if (budget < 3 || dm_rng_below(r, 100) < 30) {
		dm_tok t;
		dm_dsl_random_leaf(r, w, lag_cap, &t);
		out[0] = t;
		return 1;
	}
	int ter = budget >= 4 && dm_rng_below(r, 100) < 12;
	int a = ter ? 3 : 2, used = 0;
	for (int c = 0; c < a; c++) {
		int rest = budget - 1 - used - (a - c - 1);
		int b = 1 + (int) dm_rng_below(r, (uint32_t) (rest > 1 ? rest : 1));
		if (b > rest) b = rest;
		used += gen_rec(r, w, b, lag_cap, out + used);
	}
	int op = ter ? (dm_rng_below(r, 2) ? DSL_MED3 : DSL_SEL)
				 : DSL_ADD + (int) dm_rng_below(r, DSL_MED3 - DSL_ADD);
	memset(&out[used], 0, sizeof out[used]);
	out[used].op = (uint8_t) op;
	return used + 1;
}

void dm_dsl_random(dm_rng* r, int w, int maxtok, int lag_cap, dm_dsl* out) {
	if (maxtok > DM_DSL_MAXTOK) maxtok = DM_DSL_MAXTOK;
	if (maxtok < 1) maxtok = 1;
	memset(out, 0, sizeof *out);
	out->w = (uint8_t) w;
	int budget = 1 + (int) dm_rng_below(r, (uint32_t) maxtok);
	out->n = (uint8_t) gen_rec(r, w, budget, lag_cap, out->t);
}

// #endregion

// #region reference evaluation

void dm_dsl_ctx_of(const dm_sample* s, dm_dsl_ctx* c) {
	c->left = s->page % 8 == 0 ? NULL : s->left;
	c->parent = s->has_parent ? s->parent : NULL;
	c->module = s->has_module ? s->module : NULL;
	c->lag_c = s->lag_c;
	c->lag_s = s->lag_s;
}

static uint64_t ld_le(const uint8_t* p, int w) {
	uint64_t v = 0;
	for (int j = 0; j < w; j++) v |= (uint64_t) p[j] << (8 * j);
	return v;
}

static int64_t lag_bytes(const dm_tok* t, int w, const dm_dsl_ctx* c) {
	switch (t->op) {
		case DSL_LAG: return (int64_t) t->arg * w;
		case DSL_LC: return c->lag_c;
		case DSL_LS: return c->lag_s;
		case DSL_LSMC: return (int64_t) c->lag_s - c->lag_c;
		case DSL_LSPC: return (int64_t) c->lag_s + c->lag_c;
	}
	return 0;
}

// bytes at or after the start of element i are not decoded yet and read as zero
static uint64_t ref_lag(const dm_dsl_ctx* c, const uint8_t* cur, int i, int w, int64_t lagb) {
	if (lagb <= 0) return 0;
	int64_t lim = (int64_t) i * w;
	uint64_t v = 0;
	for (int j = 0; j < w; j++) {
		int64_t pos = lim - lagb + j;
		uint8_t b = 0;
		if (pos >= lim)
			b = 0;
		else if (pos >= 0)
			b = cur[pos];
		else if (pos >= -(int64_t) DM_PAGE && c->left)
			b = c->left[pos + DM_PAGE];
		v |= (uint64_t) b << (8 * j);
	}
	return v;
}

static uint64_t ref_par(const dm_dsl_ctx* c, int i, int w, int d) {
	int e = i + d;
	if (!c->parent || e < 0 || e * w >= (int) DM_PAGE) return 0;
	return ld_le(c->parent + (size_t) e * w, w);
}

static uint64_t ref_mod(const dm_dsl_ctx* c, int i, int w) {
	return c->module ? ld_le(c->module + (size_t) i * w, w) : 0;
}

uint64_t dm_dsl_predict_elem(const dm_dsl* p, const dm_dsl_ctx* c, const uint8_t* cur, int i) {
	uint64_t st[DM_DSL_MAXTOK];
	int sp = 0, w = p->w;
	uint64_t m = dm_dsl_mask(w);
	for (int t = 0; t < p->n; t++) {
		int op = p->t[t].op;
		if (op <= DSL_CONST) {
			uint64_t v = 0;
			switch (op) {
				case DSL_PAR: v = ref_par(c, i, w, 0); break;
				case DSL_PARM: v = ref_par(c, i, w, -1); break;
				case DSL_PARP: v = ref_par(c, i, w, 1); break;
				case DSL_MOD: v = ref_mod(c, i, w); break;
				case DSL_CONST: v = p->t[t].arg & m; break;
				default: v = ref_lag(c, cur, i, w, lag_bytes(&p->t[t], w, c));
			}
			st[sp++] = v;
		}
		else if (OPS[op].arity == 2) {
			uint64_t b = st[--sp], a = st[--sp];
			st[sp++] = dm_dsl_apply(op, a, b, 0, w);
		}
		else {
			uint64_t z = st[--sp], b = st[--sp], a = st[--sp];
			st[sp++] = dm_dsl_apply(op, a, b, z, w);
		}
	}
	return st[0];
}

void dm_dsl_predict(const dm_dsl* p, const dm_dsl_ctx* c, const uint8_t* cur, uint64_t* pred) {
	int nel = (int) DM_PAGE / p->w;
	for (int i = 0; i < nel; i++) pred[i] = dm_dsl_predict_elem(p, c, cur, i);
}

static uint64_t zigzag(uint64_t d, int w) {
	return ((d << 1) ^ (0 - (d >> (8 * w - 1)))) & dm_dsl_mask(w);
}

static uint64_t unzigzag(uint64_t z, int w) {
	return ((z >> 1) ^ (0 - (z & 1))) & dm_dsl_mask(w);
}

void dm_dsl_residuals(const dm_dsl* p, const dm_dsl_ctx* c, const uint8_t* cur, uint64_t* zz) {
	int w = p->w, nel = (int) DM_PAGE / w;
	uint64_t m = dm_dsl_mask(w);
	for (int i = 0; i < nel; i++) {
		uint64_t x = ld_le(cur + (size_t) i * w, w);
		zz[i] = zigzag((x - dm_dsl_predict_elem(p, c, cur, i)) & m, w);
	}
}

int dm_dsl_rice_L(int w) {
	return w <= 2 ? 15 : w == 4 ? 31 : 63;
}

uint32_t dm_dsl_rice_bits(const uint64_t* zz, int n, int w, int* kbest) {
	uint64_t L = (uint64_t) dm_dsl_rice_L(w), B = (uint64_t) (8 * w), best = UINT64_MAX;
	int bk = 0;
	for (int k = 0; k < 8 * w; k++) {
		uint64_t tot = 0;
		for (int e = 0; e < n; e++) {
			uint64_t q = zz[e] >> k;
			tot += q < L ? q + 1 + (uint64_t) k : L + B;
		}
		if (tot < best) {
			best = tot;
			bk = k;
		}
	}
	if (kbest) *kbest = bk;
	return (uint32_t) best;
}

uint32_t dm_dsl_ref_bits(const dm_dsl* p, const dm_sample* s) {
	dm_dsl_ctx c;
	uint64_t zz[DM_PAGE];
	dm_dsl_ctx_of(s, &c);
	dm_dsl_residuals(p, &c, s->cur, zz);
	return dm_dsl_rice_bits(zz, (int) DM_PAGE / p->w, p->w, NULL);
}

// #endregion

// #region page encode and decode

typedef struct bitw {
	dm_buf* b;
	uint32_t acc;
	int nacc;
} bitw;

static int bw_bit(bitw* w, int bit) {
	w->acc = (w->acc << 1) | (uint32_t) (bit & 1);
	if (++w->nacc < 8) return DM_OK;
	uint8_t byte = (uint8_t) w->acc;
	w->acc = 0;
	w->nacc = 0;
	return dm_buf_put(w->b, &byte, 1);
}

static int bw_bits(bitw* w, uint64_t v, int n) {
	for (int j = n - 1; j >= 0; j--) {
		int r = bw_bit(w, (int) ((v >> j) & 1));
		if (r) return r;
	}
	return DM_OK;
}

int dm_dsl_encode_page(
	const dm_dsl* p, const dm_dsl_ctx* c, const uint8_t* cur, uint8_t slot, dm_buf* out
) {
	if (!dm_dsl_valid(p)) return DM_EINVAL;
	uint64_t zz[DM_PAGE];
	int w = p->w, nel = (int) DM_PAGE / w, k, L = dm_dsl_rice_L(w), B = 8 * w;
	dm_dsl_residuals(p, c, cur, zz);
	dm_dsl_rice_bits(zz, nel, w, &k);
	uint8_t h[2] = {slot, (uint8_t) k};
	int r = dm_buf_put(out, h, 2);
	bitw bw = {out, 0, 0};
	for (int e = 0; !r && e < nel; e++) {
		uint64_t q = zz[e] >> k;
		if (q < (uint64_t) L) {
			for (uint64_t j = 0; !r && j < q; j++) r = bw_bit(&bw, 1);
			if (!r) r = bw_bit(&bw, 0);
			if (!r) r = bw_bits(&bw, k ? zz[e] & ((1ull << k) - 1) : 0, k);
		}
		else {
			for (int j = 0; !r && j < L; j++) r = bw_bit(&bw, 1);
			if (!r) r = bw_bits(&bw, zz[e], B);
		}
	}
	while (!r && bw.nacc) r = bw_bit(&bw, 0);
	return r;
}

typedef struct bitr {
	const uint8_t* p;
	size_t n, pos;
} bitr;

static int br_bit(bitr* r) {
	if (r->pos >= r->n * 8) return -1;
	int b = (r->p[r->pos >> 3] >> (7 - (r->pos & 7))) & 1;
	r->pos++;
	return b;
}

static int br_bits(bitr* r, int n, uint64_t* v) {
	uint64_t x = 0;
	for (int j = 0; j < n; j++) {
		int b = br_bit(r);
		if (b < 0) return DM_EINVAL;
		x = (x << 1) | (uint64_t) b;
	}
	*v = x;
	return DM_OK;
}

int dm_dsl_decode_page(
	const dm_dsl* p, const dm_dsl_ctx* c, const uint8_t* enc, size_t n, uint8_t* page
) {
	if (!dm_dsl_valid(p) || !enc || n < 2) return DM_EINVAL;
	int w = p->w, nel = (int) DM_PAGE / w, k = enc[1], L = dm_dsl_rice_L(w), B = 8 * w;
	if (k >= 8 * w) return DM_EINVAL;
	memset(page, 0, DM_PAGE);
	bitr r = {enc + 2, n - 2, 0};
	uint64_t m = dm_dsl_mask(w);
	for (int e = 0; e < nel; e++) {
		int q = 0;
		while (q < L) {
			int b = br_bit(&r);
			if (b < 0) return DM_EINVAL;
			if (!b) break;
			q++;
		}
		uint64_t z, low = 0;
		if (q == L) {
			if (br_bits(&r, B, &z)) return DM_EINVAL;
		}
		else {
			if (k && br_bits(&r, k, &low)) return DM_EINVAL;
			z = ((uint64_t) q << k) | low;
		}
		uint64_t x = (dm_dsl_predict_elem(p, c, page, e) + unzigzag(z, w)) & m;
		for (int j = 0; j < w; j++) page[(size_t) e * w + j] = (uint8_t) (x >> (8 * j));
	}
	if ((r.pos + 7) / 8 != n - 2) return DM_EINVAL;
	return DM_OK;
}

// #endregion

// #region staging and the scalar path

#define EXT_CUR 8192
#define EXT_N (12288 + 128)
#define PAR_Z 64
#define PAR_N (64 + 4096 + 64)
#define MOD_N (4096 + 64)
#define MAXK 64

typedef struct dm_stage {
	uint8_t ext[EXT_N] __attribute__((aligned(64)));
	uint8_t par[PAR_N] __attribute__((aligned(64)));
	uint8_t mod[MOD_N] __attribute__((aligned(64)));
} dm_stage;

// ext: 4096 zeros, the left page (zeros on a keyframe), the page, padding; par: padded parent
static void stage_sample(dm_stage* st, const dm_sample* s) {
	if (s->page % 8)
		memcpy(st->ext + 4096, s->left, DM_PAGE);
	else
		memset(st->ext + 4096, 0, DM_PAGE);
	memcpy(st->ext + EXT_CUR, s->cur, DM_PAGE);
	if (s->has_parent)
		memcpy(st->par + PAR_Z, s->parent, DM_PAGE);
	else
		memset(st->par + PAR_Z, 0, DM_PAGE);
	if (s->has_module)
		memcpy(st->mod, s->module, DM_PAGE);
	else
		memset(st->mod, 0, DM_PAGE);
}

typedef struct leafi {
	int32_t off;
	uint8_t kind; // 0 page buffer, 1 parent buffer, 2 zero, 3 module buffer
	uint64_t lmask;
} leafi;

static void leaf_info(const dm_dsl* p, const dm_sample* s, leafi* li) {
	dm_dsl_ctx c;
	dm_dsl_ctx_of(s, &c);
	int w = p->w;
	for (int t = 0; t < p->n; t++) {
		int op = p->t[t].op;
		li[t].kind = 2;
		li[t].off = 0;
		li[t].lmask = ~0ull;
		if (op == DSL_PAR || op == DSL_PARM || op == DSL_PARP) {
			li[t].kind = 1;
			li[t].off = PAR_Z + (op == DSL_PARM ? -w : op == DSL_PARP ? w : 0);
		}
		else if (op == DSL_MOD) {
			li[t].kind = 3;
		}
		else if (op < DSL_PAR) {
			int64_t lb = lag_bytes(&p->t[t], w, &c);
			if (lb > 0 && lb < 8192) {
				li[t].kind = 0;
				li[t].off = (int32_t) (EXT_CUR - lb);
				if (lb < w) li[t].lmask = (1ull << (8 * lb)) - 1;
			}
		}
	}
}

static uint32_t eval_scalar(const dm_dsl* p, const dm_sample* s, const dm_stage* st) {
	int w = p->w, nel = (int) DM_PAGE / w;
	uint64_t m = dm_dsl_mask(w), zz[DM_PAGE];
	leafi li[DM_DSL_MAXTOK];
	leaf_info(p, s, li);
	for (int i = 0; i < nel; i++) {
		uint64_t stk[DM_DSL_MAXTOK];
		int sp = 0;
		for (int t = 0; t < p->n; t++) {
			int op = p->t[t].op;
			if (op <= DSL_CONST) {
				uint64_t v = 0;
				if (op == DSL_CONST)
					v = p->t[t].arg & m;
				else if (li[t].kind == 0)
					v = ld_le(st->ext + li[t].off + (size_t) i * w, w) & li[t].lmask;
				else if (li[t].kind == 3)
					v = ld_le(st->mod + (size_t) i * w, w);
				else if (li[t].kind == 1) {
					int e = i + (op == DSL_PARM ? -1 : op == DSL_PARP ? 1 : 0);
					v = ld_le(st->par + PAR_Z + (e * w), w);
				}
				stk[sp++] = v;
			}
			else if (OPS[op].arity == 2) {
				uint64_t b = stk[--sp], a = stk[--sp];
				stk[sp++] = dm_dsl_apply(op, a, b, 0, w);
			}
			else {
				uint64_t z = stk[--sp], b = stk[--sp], a = stk[--sp];
				stk[sp++] = dm_dsl_apply(op, a, b, z, w);
			}
		}
		uint64_t x = ld_le(st->ext + EXT_CUR + (size_t) i * w, w);
		zz[i] = zigzag((x - stk[0]) & m, w);
	}
	return dm_dsl_rice_bits(zz, nel, w, NULL);
}

// #endregion

// #region vector paths

#pragma GCC diagnostic ignored "-Wpsabi"

typedef uint32_t u32x16 __attribute__((vector_size(64)));
typedef uint64_t u64x8 __attribute__((vector_size(64)));
typedef uint16_t u16x16 __attribute__((vector_size(32)));
typedef uint8_t u8x16 __attribute__((vector_size(16)));

#define BC32(x) ((u32x16){x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x})
#define BC64(x) ((u64x8){x, x, x, x, x, x, x, x})

static inline __attribute__((always_inline)) u32x16 vld32(const uint8_t* p, int w) {
	if (w == 1) {
		u8x16 b;
		memcpy(&b, p, 16);
		return __builtin_convertvector(b, u32x16);
	}
	if (w == 2) {
		u16x16 b;
		memcpy(&b, p, 32);
		return __builtin_convertvector(b, u32x16);
	}
	u32x16 v;
	memcpy(&v, p, 64);
	return v;
}

static inline __attribute__((always_inline)) u64x8 vld64(const uint8_t* p) {
	u64x8 v;
	memcpy(&v, p, 64);
	return v;
}

#define VEVAL(NAME, V, T, NL, BC, LOAD, SUMV)                                                      \
	static inline __attribute__((always_inline)) uint32_t NAME(                                    \
		const dm_dsl* p, const dm_sample* s, const dm_stage* st                                    \
	) {                                                                                            \
		const int w = p->w;                                                                        \
		const T mk = (T) dm_dsl_mask(w);                                                           \
		const T shc = (T) (8 * w - 1);                                                             \
		const T Lq = (T) dm_dsl_rice_L(w), LB = (T) (dm_dsl_rice_L(w) + 8 * w);                    \
		const int nch = (int) DM_PAGE / w / NL, K = 8 * w;                                         \
		leafi li[DM_DSL_MAXTOK];                                                                   \
		leaf_info(p, s, li);                                                                       \
		V zs[DM_PAGE / NL];                                                                        \
		const V M = BC(mk), SH = BC(shc);                                                          \
		for (int c = 0; c < nch; c++) {                                                            \
			const size_t i0 = (size_t) c * NL * (size_t) w;                                        \
			V stk[DM_DSL_MAXTOK];                                                                  \
			int sp = 0;                                                                            \
			for (int t = 0; t < p->n; t++) {                                                       \
				int op = p->t[t].op;                                                               \
				V a, b, z, mm;                                                                     \
				switch (op) {                                                                      \
					case DSL_CONST: stk[sp++] = BC((T) p->t[t].arg & mk); break;                   \
					case DSL_PAR:                                                                  \
					case DSL_PARM:                                                                 \
					case DSL_PARP: stk[sp++] = LOAD(st->par + li[t].off + i0, w); break;           \
					case DSL_MOD: stk[sp++] = LOAD(st->mod + i0, w); break;                        \
					case DSL_ADD:                                                                  \
						b = stk[--sp];                                                             \
						a = stk[--sp];                                                             \
						stk[sp++] = (a + b) & M;                                                   \
						break;                                                                     \
					case DSL_SUB:                                                                  \
						b = stk[--sp];                                                             \
						a = stk[--sp];                                                             \
						stk[sp++] = (a - b) & M;                                                   \
						break;                                                                     \
					case DSL_XOR:                                                                  \
						b = stk[--sp];                                                             \
						a = stk[--sp];                                                             \
						stk[sp++] = a ^ b;                                                         \
						break;                                                                     \
					case DSL_AND:                                                                  \
						b = stk[--sp];                                                             \
						a = stk[--sp];                                                             \
						stk[sp++] = a & b;                                                         \
						break;                                                                     \
					case DSL_OR:                                                                   \
						b = stk[--sp];                                                             \
						a = stk[--sp];                                                             \
						stk[sp++] = a | b;                                                         \
						break;                                                                     \
					case DSL_SHL:                                                                  \
						b = stk[--sp];                                                             \
						a = stk[--sp];                                                             \
						stk[sp++] = (a << (b & SH)) & M;                                           \
						break;                                                                     \
					case DSL_SHR:                                                                  \
						b = stk[--sp];                                                             \
						a = stk[--sp];                                                             \
						stk[sp++] = a >> (b & SH);                                                 \
						break;                                                                     \
					case DSL_MUL:                                                                  \
						b = stk[--sp];                                                             \
						a = stk[--sp];                                                             \
						stk[sp++] = (a * b) & M;                                                   \
						break;                                                                     \
					case DSL_MIN:                                                                  \
						b = stk[--sp];                                                             \
						a = stk[--sp];                                                             \
						mm = (V) (a < b);                                                          \
						stk[sp++] = (a & mm) | (b & ~mm);                                          \
						break;                                                                     \
					case DSL_MAX:                                                                  \
						b = stk[--sp];                                                             \
						a = stk[--sp];                                                             \
						mm = (V) (a > b);                                                          \
						stk[sp++] = (a & mm) | (b & ~mm);                                          \
						break;                                                                     \
					case DSL_AVG:                                                                  \
						b = stk[--sp];                                                             \
						a = stk[--sp];                                                             \
						stk[sp++] = (a & b) + ((a ^ b) >> 1);                                      \
						break;                                                                     \
					case DSL_MED3: {                                                               \
						z = stk[--sp];                                                             \
						b = stk[--sp];                                                             \
						a = stk[--sp];                                                             \
						mm = (V) (a < b);                                                          \
						V lo = (a & mm) | (b & ~mm), hi = (b & mm) | (a & ~mm);                    \
						mm = (V) (hi < z);                                                         \
						V tt = (hi & mm) | (z & ~mm);                                              \
						mm = (V) (lo > tt);                                                        \
						stk[sp++] = (lo & mm) | (tt & ~mm);                                        \
						break;                                                                     \
					}                                                                              \
					case DSL_SEL: {                                                                \
						z = stk[--sp];                                                             \
						b = stk[--sp];                                                             \
						a = stk[--sp];                                                             \
						mm = (V) (a != 0);                                                         \
						stk[sp++] = (b & mm) | (z & ~mm);                                          \
						break;                                                                     \
					}                                                                              \
					default:                                                                       \
						if (li[t].kind == 2)                                                       \
							stk[sp++] = BC((T) 0);                                                 \
						else                                                                       \
							stk[sp++] = LOAD(st->ext + li[t].off + i0, w) & BC((T) li[t].lmask);   \
				}                                                                                  \
			}                                                                                      \
			V cu = LOAD(st->ext + EXT_CUR + i0, w);                                                \
			V d = (cu - stk[0]) & M;                                                               \
			V sg = (V) (0 - (d >> SH));                                                            \
			zs[c] = ((d << 1) ^ sg) & M;                                                           \
		}                                                                                          \
		uint32_t best = UINT32_MAX;                                                                \
		for (int k = 0; k < K; k++) {                                                              \
			V acc = BC((T) 0);                                                                     \
			const V kv = BC((T) k), k1 = BC((T) (k + 1)), Lv = BC(Lq), Lb = BC(LB);                \
			for (int c = 0; c < nch; c++) {                                                        \
				V q = zs[c] >> kv;                                                                 \
				V mm = (V) (q < Lv);                                                               \
				acc += ((q + k1) & mm) | (Lb & ~mm);                                               \
			}                                                                                      \
			T lanes[NL];                                                                           \
			memcpy(lanes, &acc, sizeof lanes);                                                     \
			uint64_t tot = 0;                                                                      \
			for (int j = 0; j < NL; j++) tot += lanes[j];                                          \
			if (tot < best) best = (uint32_t) tot;                                                 \
		}                                                                                          \
		return best;                                                                               \
	}

#define LOAD32(p, w) vld32(p, w)
#define LOAD64(p, w) vld64(p)

VEVAL(veval32, u32x16, uint32_t, 16, BC32, LOAD32, 0)
VEVAL(veval64, u64x8, uint64_t, 8, BC64, LOAD64, 0)

__attribute__((target("avx2"))) static uint32_t eval_avx2(
	const dm_dsl* p, const dm_sample* s, const dm_stage* st
) {
	return p->w == 8 ? veval64(p, s, st) : veval32(p, s, st);
}

__attribute__((target("avx512f,avx512bw,avx512dq,avx512vl"))) static uint32_t eval_avx512(
	const dm_dsl* p, const dm_sample* s, const dm_stage* st
) {
	return p->w == 8 ? veval64(p, s, st) : veval32(p, s, st);
}

// #endregion

// #region screening driver

typedef uint32_t (*eval_fn)(const dm_dsl*, const dm_sample*, const dm_stage*);

static uint32_t eval_scalar_fn(const dm_dsl* p, const dm_sample* s, const dm_stage* st) {
	return eval_scalar(p, s, st);
}

int dm_screen_path_ok(int path) {
	if (path == DM_PATH_SCALAR || path == DM_PATH_AUTO) return 1;
#if defined(__x86_64__)
	__builtin_cpu_init();
	if (path == DM_PATH_AVX2) return __builtin_cpu_supports("avx2");
	if (path == DM_PATH_AVX512)
		return __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") &&
			   __builtin_cpu_supports("avx512dq") && __builtin_cpu_supports("avx512vl");
#endif
	return 0;
}

int dm_screen_path_resolve(int path) {
	if (path == DM_PATH_AUTO) {
		if (dm_screen_path_ok(DM_PATH_AVX512)) return DM_PATH_AVX512;
		if (dm_screen_path_ok(DM_PATH_AVX2)) return DM_PATH_AVX2;
		return DM_PATH_SCALAR;
	}
	return path;
}

typedef struct sjob {
	eval_fn fn;
	const dm_dsl* progs;
	const uint8_t* ok;
	size_t np, ns, next;
	const dm_sample* samples;
	uint32_t* bits;
} sjob;

#define SCHUNK 32

static void* screen_worker(void* u) {
	sjob* j = u;
	dm_stage* st = NULL;
	if (posix_memalign((void**) &st, 64, sizeof *st)) return NULL;
	memset(st, 0, sizeof *st);
	for (;;) {
		size_t a = __atomic_fetch_add(&j->next, SCHUNK, __ATOMIC_RELAXED);
		if (a >= j->np) break;
		size_t b = a + SCHUNK < j->np ? a + SCHUNK : j->np;
		for (size_t s = 0; s < j->ns; s++) {
			stage_sample(st, &j->samples[s]);
			for (size_t q = a; q < b; q++)
				j->bits[q * j->ns + s] =
					j->ok[q] ? j->fn(&j->progs[q], &j->samples[s], st) : UINT32_MAX;
		}
	}
	free(st);
	return NULL;
}

int dm_screen_cpu(
	int path, int nthreads, const dm_dsl* progs, size_t np, const dm_sample* samples, size_t ns,
	uint32_t* bits
) {
	if (!np || !ns) return DM_OK;
	path = dm_screen_path_resolve(path);
	if (!dm_screen_path_ok(path)) return DM_ENOTSUP;
	uint8_t* ok = malloc(np);
	if (!ok) return DM_ENOMEM;
	for (size_t i = 0; i < np; i++) ok[i] = (uint8_t) dm_dsl_valid(&progs[i]);
	sjob j = {
		path == DM_PATH_AVX512 ? eval_avx512
		: path == DM_PATH_AVX2 ? eval_avx2
							   : eval_scalar_fn,
		progs,
		ok,
		np,
		ns,
		0,
		samples,
		bits
	};
	if (nthreads < 1) nthreads = 1;
	if ((size_t) nthreads > (np + SCHUNK - 1) / SCHUNK)
		nthreads = (int) ((np + SCHUNK - 1) / SCHUNK);
	pthread_t th[64];
	if (nthreads > 64) nthreads = 64;
	int started = 0;
	for (int i = 1; i < nthreads; i++) {
		if (pthread_create(&th[started], NULL, screen_worker, &j) == 0) started++;
	}
	screen_worker(&j);
	for (int i = 0; i < started; i++) pthread_join(th[i], NULL);
	free(ok);
	return DM_OK;
}

// #endregion
