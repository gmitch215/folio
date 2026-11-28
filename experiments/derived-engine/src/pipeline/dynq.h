#ifndef DM_DYNQ_H
#define DM_DYNQ_H

#include "engine.h"

// what a dyn run observed beyond dm_dyn_result (engine.h is a contract, so these travel beside it)
typedef struct dm_dyn_obs {
	uint64_t stdout_bytes;  // bytes the guest wrote to stdout in the run that ended the fuel ladder
	uint64_t stderr_bytes;  // bytes on stderr in the same run (wasmtime's trap text included)
	uint64_t fuel_lo;       // the guest used at least this much fuel (largest budget that trapped)
	uint64_t fuel_hi;       // budget of the run that ended the ladder: an exit used at most this much
	unsigned env_mask;      // DM_ENV_* for the wasi imports the module declares
} dm_dyn_obs;

#define DM_ENV_RANDOM 1u // random_get
#define DM_ENV_CLOCK 2u  // clock_time_get
#define DM_ENV_POLL 4u   // poll_oneoff

int dm_dyn_run_obs(const dm_dyn_cfg *cfg, const char *wasm_path, const char *input_name,
	dm_dyn_result *res, dm_dyn_obs *obs, dm_error *err);

// kills dyn containers left by a daemon with another pid; how many, -1 when docker ps fails
int dm_dyn_kill_stale(const char *docker, long own_pid);

// the line of wasmtime's stderr that names the trap or error, for the run note
void dm_dyn_trap_reason(const char *err, char *out, size_t n);

// `"stdout_bytes":N,...` members without braces, for splicing into the result JSON
int dm_dyn_obs_json(const dm_dyn_obs *o, dm_buf *out);

// pages of snap that differ from img; a page past the end of either counts against zeros
uint32_t dm_dyn_pages_changed(const dm_mem *snap, const dm_mem *img);

// workload quality cut-offs (settings q2_fuel, q3_fuel, q2_pages, q3_pages)
typedef struct dm_qcfg {
	uint64_t q2_fuel, q3_fuel;
	uint32_t q2_pages, q3_pages;
} dm_qcfg;

// Q1 no snapshot beyond the instantiate image; Q3 fuel_lo >= q3_fuel and pages_changed >= q3_pages;
// every other run with a snapshot is Q2 (a startup path when it exited under q2_fuel or changed
// fewer than q2_pages). pages_changed < 0 means unknown, which cannot reach Q3
int dm_q_level(const dm_qcfg *c, int nsnaps, uint64_t fuel_lo, int64_t pages_changed);
// 1 when a Q2 run is a startup path: exited with fuel_hi under q2_fuel, or under q2_pages changed
int dm_q_startup(const dm_qcfg *c, int exited, uint64_t fuel_hi, int64_t pages_changed);

#endif
