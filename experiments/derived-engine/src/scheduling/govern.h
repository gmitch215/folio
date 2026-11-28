#ifndef DM_GOVERN_H
#define DM_GOVERN_H

#include "db.h"

#define DM_PAUSE_FETCH 1u    // resolve and fetch
#define DM_PAUSE_DYN 2u
#define DM_PAUSE_CPU 4u      // static, extract, store, codegen, price, analysis
#define DM_PAUSE_GPU 8u
#define DM_PAUSE_BIGFETCH 16u // fetches over 100 MB only

typedef struct dm_gov_in {
	double now;              // monotonic seconds
	int64_t free_root, free_sys; // bytes, -1 unknown
	int64_t spool_bytes;
	double load1;
	int own_threads;
	uint64_t net_bytes;      // rx + tx counter of the default interface, 0 unknown
	int64_t own_rate;        // bytes/s the engine itself is expected to move
	int lock_present, lock_own;
	int64_t rss;             // bytes
	int64_t mem_avail;       // MemAvailable bytes, -1 unknown
	int64_t gpu_other;       // bytes used by other processes, -1 unknown
	int tctl;                // CPU Tctl in C from k10temp, -1 unknown
} dm_gov_in;

typedef struct dm_trip {
	char name[16];
	char reason[160];
	unsigned mask;
} dm_trip;

typedef struct dm_gov {
	double net_prev_t;
	uint64_t net_prev_b;
	int net_have;
	double net_hot_since, net_quiet_since, temp_hot_since;
	int net_tripped, mem_tripped, temp_tripped;
	unsigned mask;
	dm_trip trips[10];
	int ntrips;
} dm_gov;

void dm_gov_init(dm_gov *g);
// applies every governor check; returns the pause mask and fills g->trips
unsigned dm_gov_eval(dm_gov *g, const dm_gov_in *in, const dm_cfg *cfg);
// reads the real system; the GPU is queried at most every 30 s
void dm_gov_sample(dm_gov_in *in, const char *root, int own_threads, int64_t own_rate,
	int lock_own);
// control keys gov:mask and gov:trips, read by `status`
void dm_gov_store(const dm_gov *g, dm_db *db);

// parsing seams
int dm_gov_parse_net_dev(const char *text, const char *iface, uint64_t *total);
int dm_gov_parse_default_iface(const char *route_text, char *iface, size_t n);
int64_t dm_gov_parse_gpu_mib(const char *text); // first integer line, -1 on failure

#endif
