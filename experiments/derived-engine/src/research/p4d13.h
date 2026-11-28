#ifndef DM_P4D13_H
#define DM_P4D13_H

#include "engine.h"

// derived p4 d13 <chain-dir>... --module <wasm> --out <json>
int dm_p4_d13_main(int argc, char** argv);

// the check itself: st may be NULL (no module facts), module is only recorded in the output
int dm_p4_d13(
	const char* const* dirs, int nd, const dm_static* st, const char* module, const char* out,
	dm_error* err
);

#endif
