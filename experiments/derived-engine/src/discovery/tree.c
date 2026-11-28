#include "analysis.h"
#include "util.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TREE_MAX_NODES 4096u
#define TREE_CANDIDATES 24

// #region training

typedef struct tctx {
	const dm_tsample* s;
	uint32_t* ord[DM_NFEAT]; // per feature: sample ids of the node, ordered by that feature
	uint32_t* tmp;
	double* vals;
	uint8_t* side;
	uint32_t allowed;
	int max_depth, min_leaf;
	dm_tree* t;
	dm_error* err;
} tctx;

typedef struct vpair {
	float v;
	uint32_t id;
} vpair;

static int cmp_pair(const void* a, const void* b) {
	const vpair *x = a, *y = b;
	if (x->v < y->v) return -1;
	if (x->v > y->v) return 1;
	return x->id < y->id ? -1 : x->id > y->id;
}

// lowest-id label among the allowed predictors; *cost receives its total
static int argmin(const double* s, uint32_t allowed, double* cost) {
	int best = -1;
	for (int p = 0; p < DM_NPRED; p++) {
		if (!(allowed >> p & 1)) continue;
		if (best < 0 || s[p] < s[best]) best = p;
	}
	*cost = best < 0 ? 0 : s[best];
	return best;
}

static double round3(float v) {
	return floor((double) v * 1000.0 + 0.5) / 1000.0;
}

static int add_node(dm_tree* t) {
	if (t->n >= TREE_MAX_NODES) return -1;
	dm_tnode* nn = realloc(t->nodes, (t->n + 1) * sizeof *nn);
	if (!nn) return -1;
	t->nodes = nn;
	t->nodes[t->n] = (dm_tnode){.feat = -1, .left = -1, .right = -1, .label = 0};
	return (int) t->n++;
}

static int build(tctx* c, uint32_t lo, uint32_t hi, int depth) {
	int idx = add_node(c->t);
	if (idx < 0) {
		dm_err_set(c->err, DM_ELIMIT, "tree: node cap reached or out of memory");
		return -1;
	}
	uint32_t m = hi - lo;
	double tot[DM_NPRED] = {0};
	for (uint32_t i = lo; i < hi; i++) {
		const uint16_t* cs = c->s[c->ord[0][i]].cost;
		for (int p = 0; p < DM_NPRED; p++)
			if (c->allowed >> p & 1) tot[p] += cs[p];
	}
	double lc;
	int lab = argmin(tot, c->allowed, &lc);
	c->t->nodes[idx].label = lab;
	if (depth >= c->max_depth || m < 2u * (uint32_t) c->min_leaf) return idx;

	int bf = -1;
	double bth = 0, bc = INFINITY;
	uint32_t bnl = 0;
	for (int f = 0; f < DM_NFEAT; f++) {
		const uint32_t* o = c->ord[f] + lo;
		uint32_t nu = 0;
		for (uint32_t i = 0; i < m; i++) {
			double v = round3(c->s[o[i]].feat[f]);
			if (nu == 0 || v != c->vals[nu - 1]) c->vals[nu++] = v;
		}
		uint32_t step = nu / TREE_CANDIDATES;
		if (step < 1) step = 1;
		double L[DM_NPRED] = {0};
		uint32_t j = 0;
		for (uint32_t q = step; q < nu; q += step) {
			double th = c->vals[q];
			while (j < m && (double) c->s[o[j]].feat[f] < th) {
				const uint16_t* cs = c->s[o[j]].cost;
				for (int p = 0; p < DM_NPRED; p++)
					if (c->allowed >> p & 1) L[p] += cs[p];
				j++;
			}
			if (j < (uint32_t) c->min_leaf || m - j < (uint32_t) c->min_leaf) continue;
			double R[DM_NPRED], cl, cr;
			for (int p = 0; p < DM_NPRED; p++) R[p] = tot[p] - L[p];
			argmin(L, c->allowed, &cl);
			argmin(R, c->allowed, &cr);
			if (cl + cr < bc) {
				bc = cl + cr;
				bf = f;
				bth = th;
				bnl = j;
			}
		}
	}
	if (bf < 0 || bc >= lc * 0.995) return idx;

	const uint32_t* ob = c->ord[bf] + lo;
	for (uint32_t i = 0; i < m; i++) c->side[ob[i]] = i < bnl;
	for (int g = 0; g < DM_NFEAT; g++) {
		uint32_t* o = c->ord[g] + lo;
		uint32_t nl = 0, nr = 0;
		for (uint32_t i = 0; i < m; i++) {
			if (c->side[o[i]])
				o[nl++] = o[i];
			else
				c->tmp[nr++] = o[i];
		}
		memcpy(o + nl, c->tmp, nr * sizeof *o);
	}
	int l = build(c, lo, lo + bnl, depth + 1);
	if (l < 0) return -1;
	int r = build(c, lo + bnl, hi, depth + 1);
	if (r < 0) return -1;
	dm_tnode* nd = &c->t->nodes[idx];
	nd->feat = bf;
	nd->th = bth;
	nd->left = l;
	nd->right = r;
	return idx;
}

int dm_tree_train(
	const dm_tsample* s, size_t ns, const uint32_t* ids, size_t n, uint32_t allowed, int max_depth,
	int min_leaf, dm_tree* out, dm_error* err
) {
	memset(out, 0, sizeof *out);
	if (!n || ns > UINT32_MAX || n > UINT32_MAX || !allowed || min_leaf < 1 || max_depth < 0)
		return dm_err_set(err, DM_EINVAL, "tree: empty input or bad limits");
	tctx c = {
		.s = s,
		.allowed = allowed,
		.max_depth = max_depth,
		.min_leaf = min_leaf,
		.t = out,
		.err = err
	};
	vpair* pr = malloc(n * sizeof *pr);
	c.tmp = malloc(n * sizeof *c.tmp);
	c.vals = malloc(n * sizeof *c.vals);
	c.side = calloc(ns, 1);
	for (int f = 0; f < DM_NFEAT; f++) c.ord[f] = malloc(n * sizeof **c.ord);
	int rc = DM_ENOMEM;
	if (!pr || !c.tmp || !c.vals || !c.side) goto done;
	for (int f = 0; f < DM_NFEAT; f++)
		if (!c.ord[f]) goto done;
	for (int f = 0; f < DM_NFEAT; f++) {
		for (size_t i = 0; i < n; i++) {
			uint32_t id = ids ? ids[i] : (uint32_t) i;
			pr[i] = (vpair){s[id].feat[f], id};
		}
		qsort(pr, n, sizeof *pr, cmp_pair);
		for (size_t i = 0; i < n; i++) c.ord[f][i] = pr[i].id;
	}
	int root = build(&c, 0, (uint32_t) n, 0);
	rc = root < 0 ? DM_ELIMIT : DM_OK;
	if (rc != DM_OK) dm_tree_free(out);
done:
	free(pr);
	free(c.tmp);
	free(c.vals);
	free(c.side);
	for (int f = 0; f < DM_NFEAT; f++) free(c.ord[f]);
	return rc;
}

// #endregion

// #region use and serialization

int dm_tree_predict(const dm_tree* t, const float* feat) {
	size_t i = 0;
	while (t->nodes[i].feat >= 0) {
		const dm_tnode* nd = &t->nodes[i];
		i = (double) feat[nd->feat] < nd->th ? (size_t) nd->left : (size_t) nd->right;
	}
	return t->nodes[i].label;
}

void dm_tree_free(dm_tree* t) {
	free(t->nodes);
	t->nodes = NULL;
	t->n = 0;
}

int dm_tree_write(const dm_tree* t, dm_buf* out) {
	if (dm_buf_printf(out, "dmtree 1 %zu\n", t->n) < 0) return DM_ENOMEM;
	for (size_t i = 0; i < t->n; i++) {
		const dm_tnode* nd = &t->nodes[i];
		if (dm_buf_printf(
				out, "%d %.17g %d %d %d\n", nd->feat, nd->th, nd->left, nd->right, nd->label
			) < 0)
			return DM_ENOMEM;
	}
	return DM_OK;
}

int dm_tree_read(const char* text, dm_tree* out, const char** rest, dm_error* err) {
	memset(out, 0, sizeof *out);
	size_t n = 0;
	int used = 0;
	if (sscanf(text, "dmtree 1 %zu\n%n", &n, &used) != 1 || !used || n == 0 || n > TREE_MAX_NODES)
		return dm_err_set(err, DM_EINVAL, "tree: bad header");
	out->nodes = calloc(n, sizeof *out->nodes);
	if (!out->nodes) return dm_err_set(err, DM_ENOMEM, "tree: out of memory");
	out->n = n;
	const char* p = text + used;
	for (size_t i = 0; i < n; i++) {
		int f = 0, l = 0, r = 0, lab = 0, k = 0;
		double th = 0;
		int ok = sscanf(p, "%d %lf %d %d %d\n%n", &f, &th, &l, &r, &lab, &k) == 5 && k > 0;
		ok = ok && f >= -1 && f < DM_NFEAT && lab >= 0 && lab < DM_NPRED;
		if (ok && f < 0)
			ok = l == -1 && r == -1;
		else if (ok)
			ok = l > (int) i && r > (int) i && (size_t) l < n && (size_t) r < n;
		if (!ok) {
			dm_tree_free(out);
			return dm_err_set(err, DM_EINVAL, "tree: bad node %zu", i);
		}
		out->nodes[i] = (dm_tnode){.feat = f, .th = th, .left = l, .right = r, .label = lab};
		p += k;
	}
	*rest = p;
	return DM_OK;
}

static void indent(dm_buf* o, int d) {
	for (int i = 0; i < d; i++) dm_buf_put(o, "\t", 1);
}

// the C and TypeScript bodies share one syntax: nested comparisons ending in returns
static int emit_node(const dm_tree* t, size_t i, int d, dm_buf* o) {
	const dm_tnode* nd = &t->nodes[i];
	int rc = 0;
	indent(o, d);
	if (nd->feat < 0) return dm_buf_printf(o, "return %d;\n", nd->label);
	if ((rc = dm_buf_printf(o, "if (f[%d] < %.17g) {\n", nd->feat, nd->th))) return rc;
	if ((rc = emit_node(t, (size_t) nd->left, d + 1, o))) return rc;
	indent(o, d);
	if ((rc = dm_buf_put(o, "} else {\n", 9))) return rc;
	if ((rc = emit_node(t, (size_t) nd->right, d + 1, o))) return rc;
	indent(o, d);
	return dm_buf_put(o, "}\n", 2);
}

int dm_tree_emit_c(const dm_tree* t, const char* name, dm_buf* out) {
	int rc = dm_buf_printf(
		out,
		"/* generated by the folio derived-memory analysis; do not edit */\n"
		"int %s(const float f[%d])\n{\n",
		name, DM_NFEAT
	);
	if (!rc) rc = emit_node(t, 0, 1, out);
	return rc ? rc : dm_buf_put(out, "}\n", 2);
}

int dm_tree_emit_ts(const dm_tree* t, const char* name, dm_buf* out) {
	int rc = dm_buf_printf(
		out,
		"// generated by the folio derived-memory analysis; do not edit\n"
		"export function %s(f: ArrayLike<number>): number {\n",
		name
	);
	if (!rc) rc = emit_node(t, 0, 1, out);
	return rc ? rc : dm_buf_put(out, "}\n", 2);
}

// #endregion
