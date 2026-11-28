#ifndef DM_M13SIM_H
#define DM_M13SIM_H

#include "engine.h"

// #region simulator

// trace-driven residency simulation of the sampled access ring (instr.h)
// every figure it writes comes from a 1-in-DM_INSTR_SAMPLE_EVERY sample and is labelled so

enum
{
	DM_SIM_LRU,
	DM_SIM_LFU,
	DM_SIM_BELADY,
	DM_SIM_REGION,
	DM_SIM_N_REPL
};

#define DM_SIM_DIRECT 1u       // reads of a direct-capable page are served without materialising it
#define DM_SIM_WRITE_NATIVE 2u // a written page stays native and is never evicted
#define DM_SIM_REGION_PAGES 16u
#define DM_M13SIM_VERSION 2u

typedef struct dm_sim_access {
	uint32_t page;
	uint8_t write;
} dm_sim_access;

// the best standalone form of one page, from the M13 sidecar or the profile
typedef struct dm_sim_page {
	uint32_t bytes; // derived size
	uint8_t direct; // 1 when one byte of the form reads without decoding the page
	uint8_t pred;   // DM_P_* of the form, for the decode cost
} dm_sim_page;

// costs in ns, from the M13 report (get_ns_median, full_decode_ns_median)
typedef struct dm_sim_costs {
	double base_ns;             // modeled work per access, the overhead denominator
	double access_scale;        // real accesses one trace access stands for; 0 reads as 1
	double native_ns;           // one read of a native byte
	double direct_ns;           // one read through a direct form
	double decode_ns[DM_NPRED]; // full decode of one page, by predictor
} dm_sim_costs;

typedef struct dm_sim_row {
	int repl;
	unsigned flags;
	uint32_t frames;
	uint64_t accesses, hits, materialisations, direct_reads, writebacks, overflow;
	double expansion; // logical bytes over the mean physical bytes
	double overhead;  // modeled extra time over the modeled work of the real accesses
	// the same extra time over the work of the sampled accesses only, which is access_scale times
	// larger; each sampled miss is charged as one real miss, so this is the upper bound
	double overhead_upper;
} dm_sim_row;

// one policy over the sampled trace; t[i].page < npages. Counts are per sample.
int dm_m13sim_policy(
	const dm_sim_access* t, size_t n, const dm_sim_page* pg, uint32_t npages, int repl,
	unsigned flags, uint32_t frames, const dm_sim_costs* c, dm_sim_row* out
);

// index of the row with the largest expansion whose overhead is within budget (ties go to the lower
// overhead); -1 when no row fits
long dm_m13sim_pick(const dm_sim_row* rows, size_t n, double budget);
// the same on overhead_upper
long dm_m13sim_pick_upper(const dm_sim_row* rows, size_t n, double budget);

// simulates workload's counter boundaries under keep/m13/counters and writes keep/m13/sim/<w>.json.
// classes and report may be NULL: then the trace and window statistics are written and the policies
// are not
int dm_m13sim_workload(
	const char* keep, uint64_t workload, const char* classes, const char* report, double base_ns,
	dm_error* err
);

// simulates every workload under keep/m13/counters whose keep/m13/sim/<w>.json is missing or older
// than its counters or class table; policies run when a class table exists and report is given.
// Workloads with fewer than two boundaries count as skipped, a failed one is logged and counted
int dm_m13sim_refresh(
	const char* keep, const char* report, int* ran, int* skipped, int* failed, dm_error* err
);

// derived m13 simulate <workload> [--classes F] [--report F] [--base-ns NS] | all --report F
// argv as cmd_m13 receives it, argv[1] being "simulate"
int dm_m13_simulate_main(int argc, char** argv);

// #endregion

#endif
