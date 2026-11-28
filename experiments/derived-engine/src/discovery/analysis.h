#ifndef DM_ANALYSIS_H
#define DM_ANALYSIS_H

#include "engine.h"
#include <stddef.h>
#include <stdint.h>

// #region selector tree

// one training sample: the features and the normalized costs (raw column = DM_PAGE + 4)
typedef struct dm_tsample {
	uint32_t family;
	float feat[DM_NFEAT];
	uint16_t cost[DM_NPRED];
} dm_tsample;

typedef struct dm_tnode {
	int feat;  // -1 for a leaf
	double th; // goes left when (double)feat value < th
	int left, right;
	int label; // predictor id
} dm_tnode;

typedef struct dm_tree {
	size_t n;
	dm_tnode* nodes; // nodes[0] is the root; children always follow their parent
} dm_tree;

// trains a cost-minimizing CART over the samples ids (NULL: all n samples); labels are limited to
// the predictors in allowed
int dm_tree_train(
	const dm_tsample* s, size_t ns, const uint32_t* ids, size_t n, uint32_t allowed, int max_depth,
	int min_leaf, dm_tree* out, dm_error* err
);
int dm_tree_predict(const dm_tree* t, const float* feat);
void dm_tree_free(dm_tree* t);
int dm_tree_write(const dm_tree* t, dm_buf* out);
// parses one tree from text; *rest is set to the first byte after it
int dm_tree_read(const char* text, dm_tree* out, const char** rest, dm_error* err);
int dm_tree_emit_c(const dm_tree* t, const char* name, dm_buf* out);
int dm_tree_emit_ts(const dm_tree* t, const char* name, dm_buf* out);

// #endregion

// #region analysis

// prices the test split with the tree and catalog in tree_path; refuses unless ROOT/ctl/frozen-ok
// exists (ROOT is the parent of rows_dir) and out_json does not exist yet
int dm_analysis_frozen(
	const char* rows_dir, const char* tree_path, const char* out_json, dm_error* err
);
// percentile bootstrap over families; num and den are nfam x nr, row-major; ratio = sum num / sum
// den
int dm_boot_ci(
	size_t nfam, size_t nr, const double* num, const double* den, uint64_t seed, int reps,
	double* lo, double* hi
);

// #endregion

#endif
