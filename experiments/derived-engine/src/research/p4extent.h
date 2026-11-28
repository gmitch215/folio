#ifndef DM_P4EXTENT_H
#define DM_P4EXTENT_H

#include "engine.h"

// derived p4 extent <chain-dir>... --out <json> --summary <txt> --recipes <json> --batch <list>
//   [--exclude <dir/stem>]...
typedef struct {
	const char* const* dirs;
	int nd;
	const char* const* excl;
	int nexcl;
	const char *out, *summary, *recipes, *batch;
} dm_p4_extent_opts;

int dm_p4_extent(const dm_p4_extent_opts* o, dm_error* err);
int dm_p4_extent_main(int argc, char** argv);

#endif
