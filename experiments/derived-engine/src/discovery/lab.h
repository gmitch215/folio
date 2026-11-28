#ifndef DM_LAB_H
#define DM_LAB_H

#include <stdio.h>

#include "dsl.h"

enum dm_lab_arch
{
	LAB_RANDOM,
	LAB_AFFINE,
	LAB_GRADIENT,
	LAB_RELOC,
	LAB_ALLOC_TINY,
	LAB_ALLOC_DL,
	LAB_RECORDS,
	LAB_COMPOSED,
	LAB_PRNG,
	LAB_MUTGRAPH,
	// planted operators: the DSL builds them, no base predictor contains them
	LAB_P_PLANAR,  // x[i-4] + x[i-256] - x[i-260]
	LAB_P_DDELTA,  // delta of delta
	LAB_P_XOR,     // xor of two lags
	LAB_P_PARADD,  // par[i] + d at w = 4
	LAB_P_AVG2D,   // avg(x[i-C], x[i-S])
	LAB_P_PARGRAD, // par[i] + x[i-1] - par[i-1]
	LAB_P_MODPAR,  // mod[i] + par[i] at w = 4
	LAB_NARCH
};

#define LAB_FIRST_PLANTED LAB_P_PLANAR
#define LAB_NPLANTED (LAB_NARCH - LAB_FIRST_PLANTED)

typedef struct dm_lab_truth {
	int arch;
	char name[24];
	char program[160]; // generating program in DSL form, "" when the process has none
	char params[200];
} dm_lab_truth;

const char* dm_lab_name(int arch);
int dm_lab_planted_text(int arch, uint64_t lab_seed, char* out, size_t n);
// one sample of an archetype; idx and the lab seed decide every byte
int dm_lab_gen(int arch, uint64_t lab_seed, uint32_t idx, dm_sample* out, dm_lab_truth* truth);
// cost in bytes of the best base predictor on the sample (4100 when none applies), and its id
int dm_lab_base_cost(const dm_sample* s, int* best_pred);

typedef struct dm_lab_cfg {
	const char* dir; // own pool and checkpoint directory (created)
	uint64_t seed;
	int per_arch;         // samples kept per archetype (500)
	int threshold;        // keep a sample when its base cost exceeds this (2048)
	double duration_s;    // search time (1200)
	double check_every_s; // search step between looks at the new candidates (10)
	int use_gpu, nthreads;
	int verbose;
	dm_search_cfg search;
	int (*go)(void* u); // when set and it returns 0 the search stops and the report is interrupted
	void* go_u;
} dm_lab_cfg;

void dm_lab_cfg_defaults(dm_lab_cfg* c);

typedef struct dm_lab_op {
	int arch;
	char name[24];
	char planted[160];
	int status;                         // 0 failed, 1 equivalent or better, 2 recovered
	double recovered_s, better_s;       // seconds into the search, -1 when never
	uint32_t planted_bytes, best_bytes; // validation samples of the operator
	uint32_t nval;
	char best[160]; // best program found for the operator (train measure)
} dm_lab_op;

typedef struct dm_lab_report {
	dm_lab_op op[LAB_NPLANTED];
	uint32_t kept[LAB_NARCH], attempts[LAB_NARCH];
	size_t ntrain, nval;
	uint64_t evaluated, page_evals;
	double elapsed_s;
	int gpu;
	size_t npop;
	int interrupted;
} dm_lab_report;

int dm_lab_run(const dm_lab_cfg* cfg, dm_lab_report* rep, dm_error* err);
void dm_lab_report_print(const dm_lab_report* r, FILE* f);
// one run as JSON (M12): seed, time, search totals and each planted operator's status; malloc'd
char* dm_lab_report_json(const dm_lab_report* r, uint64_t seed, int64_t at);

#endif
