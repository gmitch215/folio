#include "ctl.h"
#include "dsl.h"
#include "dynq.h"
#include "lab.h"
#include "log.h"
#include "m13.h"
#include "m13sim.h"
#include "pools.h"
#include "safeio.h"
#include "scheduler.h"
#include "shard.h"
#include "stage.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

#define MAXSTAGES 24
#define MAXACT 256

struct dm_sched {
	char db_path[600];
	pthread_mutex_t mu;
	pthread_cond_t cv;
	dm_stage st[MAXSTAGES];
	int nst;
	int stage_active[MAXSTAGES];
	int notbuilt[MAXSTAGES];
	int used[DM_NSLOT];
	int active;
	struct {
		const char* table;
		int64_t id;
		char owner[40];
	} act[MAXACT];
	int nact;
	dm_cfg cfg;
	unsigned gov_mask;
	int stop, run_id, own_lock;
	uint64_t seq;
	char paused[1024];
	int pause_all;
	char only[24];
	int wake;                   // a job thread finished since the last tick
	double last_try[MAXSTAGES]; // dm_mono() of the stage's last claim attempt, 0 never
};

// #region lifecycle

dm_sched* dm_sched_new(const char* db_path) {
	dm_sched* s = calloc(1, sizeof *s);
	if (!s) return NULL;
	snprintf(s->db_path, sizeof s->db_path, "%s", db_path);
	pthread_mutex_init(&s->mu, NULL);
	pthread_cond_init(&s->cv, NULL);
	dm_cfg_defaults(&s->cfg);
	s->run_id = 1;
	return s;
}

void dm_sched_free(dm_sched* s) {
	free(s);
}

int dm_sched_register(dm_sched* s, const dm_stage* st) {
	if (s->nst == MAXSTAGES) return DM_ELIMIT;
	s->st[s->nst++] = *st;
	return DM_OK;
}

void dm_sched_register_defaults(dm_sched* s) {
	dm_stages_register(s);
}

const dm_cfg* dm_sched_cfg(dm_sched* s) {
	return &s->cfg;
}
int dm_sched_run_id(dm_sched* s) {
	return s->run_id;
}
void dm_sched_set_run_id(dm_sched* s, int run) {
	s->run_id = run;
}

unsigned dm_sched_gov_mask(dm_sched* s) {
	pthread_mutex_lock(&s->mu);
	unsigned m = s->gov_mask;
	pthread_mutex_unlock(&s->mu);
	return m;
}

void dm_sched_set_gov_mask(dm_sched* s, unsigned mask) {
	pthread_mutex_lock(&s->mu);
	s->gov_mask = mask;
	pthread_mutex_unlock(&s->mu);
}

void dm_sched_set_stop(dm_sched* s, int stop) {
	pthread_mutex_lock(&s->mu);
	s->stop = stop;
	dm_stop_flag = stop != 0;
	pthread_cond_broadcast(&s->cv);
	pthread_mutex_unlock(&s->mu);
}

void dm_sched_own_lock(dm_sched* s, int delta) {
	pthread_mutex_lock(&s->mu);
	s->own_lock += delta;
	pthread_mutex_unlock(&s->mu);
}

int dm_sched_own_lock_held(dm_sched* s) {
	return s->own_lock > 0;
}

int dm_sched_slots_used(dm_sched* s, int slot) {
	pthread_mutex_lock(&s->mu);
	int n = s->used[slot];
	pthread_mutex_unlock(&s->mu);
	return n;
}

// each restore runs at its own net_rate / 2 cap, so restores add up like fetch slots
int64_t dm_sched_own_rate(const dm_cfg* c, int fetching, int uploading, int restoring) {
	int fp = c->fetch_parallel ? c->fetch_parallel : 1;
	return (int64_t) fetching * (c->net_rate / fp) + (uploading ? c->net_rate : 0) +
		   (int64_t) restoring * (c->net_rate / 2);
}

// 1 when a job finished since the last call; the daemon loop then ticks without waiting for the
// second
static int take_wake(dm_sched* s) {
	pthread_mutex_lock(&s->mu);
	int w = s->wake;
	s->wake = 0;
	pthread_mutex_unlock(&s->mu);
	return w;
}

int dm_sched_active(dm_sched* s) {
	pthread_mutex_lock(&s->mu);
	int n = s->active;
	pthread_mutex_unlock(&s->mu);
	return n;
}

int dm_sched_wait_idle(dm_sched* s, double timeout_s) {
	double end = dm_mono() + timeout_s;
	pthread_mutex_lock(&s->mu);
	while (s->active > 0) {
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_nsec += 50 * 1000 * 1000;
		if (ts.tv_nsec >= 1000000000L) ts.tv_sec++, ts.tv_nsec -= 1000000000L;
		pthread_cond_timedwait(&s->cv, &s->mu, &ts);
		if (dm_mono() > end) break;
	}
	int idle = s->active == 0;
	pthread_mutex_unlock(&s->mu);
	return idle;
}

int dm_sched_not_built(dm_sched* s, const char* stage) {
	for (int i = 0; i < s->nst; i++)
		if (strcmp(s->st[i].name, stage) == 0) return s->notbuilt[i];
	return 0;
}

void dm_sched_renew_leases(dm_sched* s, dm_db* db, int ttl_s) {
	struct {
		const char* table;
		int64_t id;
		char owner[40];
	} copy[MAXACT];
	pthread_mutex_lock(&s->mu);
	int n = s->nact;
	memcpy(copy, s->act, (size_t) n * sizeof copy[0]);
	pthread_mutex_unlock(&s->mu);
	for (int i = 0; i < n; i++) dm_lease_renew(db, copy[i].table, copy[i].id, copy[i].owner, ttl_s);
}

// #endregion

// #region jobs

typedef struct jobarg {
	dm_sched* s;
	int si;
	dm_job job;
} jobarg;

static void default_finish(dm_sched* s, int si, dm_db* db, dm_job* j, int rc, dm_error* err) {
	const dm_stage* st = &s->st[si];
	if (rc == DM_OK && j->release_s > 0) {
		dm_lease_release(db, st->table, j->id, st->from, j->release_s);
	}
	else if (rc == DM_OK) {
		if (!j->deferred)
			dm_lease_done(
				db, st->table, j->id, j->owner,
				strcmp(st->table, "shards") == 0 ? "uploaded" : "done"
			);
	}
	else if (rc == DM_ENOTSUP) {
		s->notbuilt[si] = 1;
		char k[64];
		snprintf(k, sizeof k, "notbuilt:%s", st->name);
		dm_ctl_put(db, k, "1");
		dm_log(DM_LOG_WARN, "stage %s is not built; jobs stay pending", st->name);
		dm_lease_release(db, st->table, j->id, st->from, 0);
	}
	else if (rc == DM_EDISCARD) {
		dm_lease_discard(db, st->table, j->id, j->owner, err->msg[0] ? err->msg : "discarded");
		dm_log(DM_LOG_INFO, "%s job %lld discarded: %s", st->name, (long long) j->id, err->msg);
	}
	else if (dm_stop_flag) {
		// interrupted by a stop, not a failure: the job reruns at the next start without an attempt
		dm_lease_release(db, st->table, j->id, st->from, 0);
		dm_log(
			DM_LOG_INFO, "%s job %lld interrupted by stop; back to pending", st->name,
			(long long) j->id
		);
	}
	else {
		dm_lease_fail(
			db, st->table, j->id, j->owner, st->from, err->msg[0] ? err->msg : "failed",
			s->cfg.max_attempts
		);
		dm_log(DM_LOG_WARN, "%s job %lld failed: %s", st->name, (long long) j->id, err->msg);
	}
}

static void* job_main(void* p) {
	jobarg* a = p;
	dm_sched* s = a->s;
	const dm_stage* st = &s->st[a->si];
	dm_db* db = NULL;
	dm_error err = {0};
	if (dm_db_open(s->db_path, &db, &err) == DM_OK) {
		int rc = st->run(s, db, &a->job, &err);
		if (st->finish)
			st->finish(s, db, &a->job, rc, &err);
		else
			default_finish(s, a->si, db, &a->job, rc, &err);
		dm_db_close(db);
	}
	else {
		dm_log(DM_LOG_ERROR, "job thread cannot open db: %s", err.msg);
	}
	pthread_mutex_lock(&s->mu);
	s->used[st->slot]--;
	if (st->take_cpu) s->used[DM_SLOT_CPU]--;
	s->stage_active[a->si]--;
	s->active--;
	for (int i = 0; i < s->nact; i++)
		if (strcmp(s->act[i].owner, a->job.owner) == 0) {
			s->act[i] = s->act[--s->nact];
			break;
		}
	s->wake = 1;
	pthread_cond_broadcast(&s->cv);
	pthread_mutex_unlock(&s->mu);
	free(a);
	return NULL;
}

static int in_list(const char* list, const char* name) {
	size_t n = strlen(name);
	for (const char* p = list; *p;) {
		const char* e = strchr(p, ',');
		size_t l = e ? (size_t) (e - p) : strlen(p);
		if (l == n && strncmp(p, name, n) == 0) return 1;
		p += l + (e ? 1 : 0);
	}
	return 0;
}

static int slot_cap(const dm_sched* s, int slot) {
	switch (slot) {
		case DM_SLOT_CPU: return s->cfg.cpu_slots;
		case DM_SLOT_FETCH: return s->cfg.fetch_parallel;
		case DM_SLOT_DYN: return s->cfg.dyn_parallel;
		// one stream to R2 carries about 1.2 MiB/s from paisley and four carry 3.1
		case DM_SLOT_UPLOAD: return s->cfg.upload_parallel > 0 ? s->cfg.upload_parallel : 1;
		default: return 1;
	}
}

// caller holds mu; reserves the slots when it returns 1
static int reserve(dm_sched* s, int si) {
	const dm_stage* st = &s->st[si];
	if (s->stop || s->notbuilt[si] || s->pause_all) return 0;
	if (s->only[0] && strcmp(s->only, st->name) != 0) return 0;
	char needle[40];
	snprintf(needle, sizeof needle, "|%s|", st->name);
	if (strstr(s->paused, needle)) return 0;
	if (!in_list(s->cfg.stages, "all") &&
		!in_list(s->cfg.stages, strcmp(st->name, "snappack") == 0 ? "store" : st->name))
		return 0;
	if (st->pause_bit && (s->gov_mask & st->pause_bit)) return 0;
	if (s->used[st->slot] >= slot_cap(s, st->slot)) return 0;
	if (st->take_cpu && s->used[DM_SLOT_CPU] >= s->cfg.cpu_slots) return 0;
	int mp = strcmp(st->name, "m13") == 0 ? s->cfg.m13_parallel : st->max_parallel;
	if (mp && s->stage_active[si] >= mp) return 0;
	s->used[st->slot]++;
	if (st->take_cpu) s->used[DM_SLOT_CPU]++;
	s->stage_active[si]++;
	s->active++;
	return 1;
}

static void unreserve(dm_sched* s, int si) {
	const dm_stage* st = &s->st[si];
	pthread_mutex_lock(&s->mu);
	s->used[st->slot]--;
	if (st->take_cpu) s->used[DM_SLOT_CPU]--;
	s->stage_active[si]--;
	s->active--;
	pthread_cond_broadcast(&s->cv);
	pthread_mutex_unlock(&s->mu);
}

static int pause_cb(void* u, sqlite3_stmt* st) {
	dm_sched* s = u;
	const char* k = (const char*) sqlite3_column_text(st, 0) + 6;
	if (strcmp(k, "all") == 0)
		s->pause_all = 1;
	else if (strlen(s->paused) + strlen(k) + 2 < sizeof s->paused) {
		strcat(s->paused, k);
		strcat(s->paused, "|");
	}
	return 0;
}

static int claim_generic(dm_sched* s, const dm_stage* st, dm_db* db, dm_job* j) {
	char extra[512];
	if (strcmp(st->table, "jobs") == 0)
		snprintf(
			extra, sizeof extra, "stage='%s'%s%s", st->name, st->extra ? " AND " : "",
			st->extra ? st->extra : ""
		);
	else
		snprintf(extra, sizeof extra, "%s", st->extra ? st->extra : "");
	int rc = dm_lease_claim(db, st->table, st->from, extra, j->owner, DM_LEASE_TTL, &j->id);
	if (rc == 1 && strcmp(st->table, "jobs") == 0)
		j->ref = dm_db_i64(db, 0, "SELECT ref FROM jobs WHERE id=?", "l", j->id);
	(void) s;
	return rc;
}

// reserves, claims and starts one job of stage si; 1 when a job started
static int start_one(dm_sched* s, dm_db* db, int si) {
	pthread_mutex_lock(&s->mu);
	int ok = reserve(s, si);
	uint64_t n = ++s->seq;
	pthread_mutex_unlock(&s->mu);
	if (!ok) return 0;
	const dm_stage* st = &s->st[si];
	jobarg* a = calloc(1, sizeof *a);
	if (!a) {
		unreserve(s, si);
		return 0;
	}
	a->s = s;
	a->si = si;
	snprintf(a->job.owner, sizeof a->job.owner, "%d.%llu", (int) getpid(), (unsigned long long) n);
	int c = st->claim ? st->claim(s, db, &s->cfg, &a->job) : claim_generic(s, st, db, &a->job);
	s->last_try[si] = dm_mono();
	if (c != 1) {
		free(a);
		unreserve(s, si);
		return 0;
	}
	pthread_mutex_lock(&s->mu);
	if (s->nact < MAXACT) {
		s->act[s->nact].table = st->table;
		s->act[s->nact].id = a->job.id;
		snprintf(s->act[s->nact].owner, sizeof s->act[0].owner, "%s", a->job.owner);
		s->nact++;
	}
	pthread_mutex_unlock(&s->mu);
	pthread_t th;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	pthread_attr_setstacksize(&at, 1 << 20);
	if (pthread_create(&th, &at, job_main, a) != 0) {
		dm_lease_release(db, st->table, a->job.id, st->from, 5);
		pthread_mutex_lock(&s->mu);
		if (s->nact) s->nact--;
		pthread_mutex_unlock(&s->mu);
		free(a);
		unreserve(s, si);
		pthread_attr_destroy(&at);
		return 0;
	}
	pthread_attr_destroy(&at);
	return 1;
}

int dm_sched_tick(dm_sched* s, dm_db* db) {
	dm_cfg cfg;
	dm_cfg_load(db, &cfg);
	pthread_mutex_lock(&s->mu);
	s->cfg = cfg;
	s->paused[0] = 0;
	s->pause_all = 0;
	pthread_mutex_unlock(&s->mu);
	dm_db_each(db, "SELECT k FROM control WHERE k LIKE 'pause:%' AND v='1'", "", pause_cb, s);
	// paused is a '|'-delimited list; add a leading delimiter for the match in reserve
	char tmp[1024];
	snprintf(tmp, sizeof tmp, "|%s", s->paused);
	pthread_mutex_lock(&s->mu);
	snprintf(s->paused, sizeof s->paused, "%s", tmp);
	pthread_mutex_unlock(&s->mu);

	int started = 0;
	// downstream stages come first, so a steady backlog there starved the upstream cpu stages
	// (extract sat 22 min behind price and snappack, 2026-11-28): a stage that could not reach its
	// claim for starve_ms, its slots always taken, gets the next free slot first
	double now = dm_mono();
	int seen[MAXSTAGES] = {0};
	for (;;) {
		int pick = -1;
		for (int si = 0; si < s->nst; si++)
			if (!seen[si] && (now - s->last_try[si]) * 1000 > s->cfg.starve_ms &&
				(pick < 0 || s->last_try[si] < s->last_try[pick]))
				pick = si;
		if (pick < 0) break;
		seen[pick] = 1;
		started += start_one(s, db, pick);
	}
	for (int si = 0; si < s->nst; si++)
		while (start_one(s, db, si)) started++;
	return started;
}

// #endregion

// #region periodic threads

static volatile sig_atomic_t g_term;
static volatile int g_discovery_on, g_analysis_busy, g_discovery_stop, g_pools_busy, g_imports_busy;

#define STOP_INFLIGHT_S 45
#define STOP_BUDGET_S 80

static void on_term(int sig) {
	(void) sig;
	g_term = 1;
	dm_stop_flag = 1;
}

typedef struct {
	dm_sched* s;
} pthread_arg;

// M12: one lab run of LAB_RUN_S every LAB_EVERY_S (about 6% of GPU time; the lab cap is 25%), a new
// seed each run so recall carries a spread; a run cut short by a stop or a GPU pause is not
// recorded
#define LAB_EVERY_S (6 * 3600)
#define LAB_RUN_S 1200

static int lab_go(void* u) {
	dm_sched* s = u;
	return !g_discovery_stop && !g_term && s->cfg.gpu && !(dm_sched_gov_mask(s) & DM_PAUSE_GPU) &&
		   !s->stop && !s->pause_all && !strstr(s->paused, "|discovery|");
}

static void lab_maybe(dm_sched* s, dm_db* db) {
	char v[64];
	int64_t last = dm_ctl_get(db, "lab:last_at", v, sizeof v) == 0 ? atoll(v) : 0;
	if (dm_now() - last < LAB_EVERY_S) return;
	int64_t runs = dm_ctl_get(db, "lab:runs", v, sizeof v) == 0 ? atoll(v) : 0;
	char dir[PATH_MAX], rdir[PATH_MAX], path[PATH_MAX + 32];
	dm_path(dir, sizeof dir, "keep/lab");
	dm_path(rdir, sizeof rdir, "keep/lab/runs");
	dm_lab_cfg c;
	dm_lab_cfg_defaults(&c);
	c.dir = dir;
	c.seed = (uint64_t) runs + 1;
	c.duration_s = LAB_RUN_S;
	c.nthreads = 1;
	c.go = lab_go;
	c.go_u = s;
	dm_lab_report r;
	dm_error e = {0};
	// the GPU's sample slots are global: a live discovery search would screen against lab samples
	// and lose the GPU when the lab's search is freed
	if (dm_discovery_suspend(&e))
		dm_log(DM_LOG_WARN, "lab: discovery checkpoint before the run failed: %s", e.msg);
	dm_log(
		DM_LOG_INFO, "lab: run %lld starting (seed %llu, %d s)", (long long) runs + 1,
		(unsigned long long) c.seed, LAB_RUN_S
	);
	int rc = dm_lab_run(&c, &r, &e);
	snprintf(v, sizeof v, "%lld", (long long) dm_now());
	if (rc) {
		dm_ctl_put(db, "lab:last_at", v);
		dm_log(DM_LOG_WARN, "lab: run failed: %s", e.msg);
		return;
	}
	if (r.interrupted) {
		dm_log(DM_LOG_INFO, "lab: run interrupted after %.0f s, not recorded", r.elapsed_s);
		return;
	}
	char* js = dm_lab_report_json(&r, c.seed, dm_now());
	snprintf(path, sizeof path, "%s/%llu.json", rdir, (unsigned long long) c.seed);
	if (!js || dm_mkdir_p(rdir, &e) || dm_write_file(path, js, strlen(js), &e)) {
		dm_log(DM_LOG_WARN, "lab: cannot write %s: %s", path, js ? e.msg : "out of memory");
		free(js);
		dm_ctl_put(db, "lab:last_at", v);
		return;
	}
	free(js);
	int rec = 0, mat = 0;
	for (int k = 0; k < LAB_NPLANTED; k++) {
		rec += r.op[k].status == 2;
		mat += r.op[k].status >= 1;
	}
	dm_ctl_put(db, "lab:last_at", v);
	snprintf(v, sizeof v, "%lld", (long long) runs + 1);
	dm_ctl_put(db, "lab:runs", v);
	dm_log(
		DM_LOG_INFO,
		"lab: run %lld: %d of %d planted operators recovered, %d matched, %llu programs",
		(long long) runs + 1, rec, LAB_NPLANTED, mat, (unsigned long long) r.evaluated
	);
}

static void* discovery_main(void* p) {
	dm_sched* s = ((pthread_arg*) p)->s;
	free(p);
	g_discovery_on = 1;
	dm_db* ddb = NULL;
	int q4_listed = 0;
	while (!g_discovery_stop && !g_term) {
		unsigned mask = dm_sched_gov_mask(s);
		if (!s->cfg.gpu || (mask & DM_PAUSE_GPU) || s->stop || s->pause_all ||
			strstr(s->paused, "|discovery|")) {
			struct timespec ts = {1, 0};
			nanosleep(&ts, NULL);
			continue;
		}
		if (s->cfg.lab) {
			if (!ddb) dm_db_open(s->db_path, &ddb, NULL);
			if (ddb) lab_maybe(s, ddb);
		}
		if (!ddb) dm_db_open(s->db_path, &ddb, NULL);
		if (ddb) {
			char v[16];
			int sh[3];
			static const char* const key[3] = {
				"disc_share_residual", "disc_share_access", "disc_share_mutation"
			};
			static const int dflt[3] = {50, 30, 20};
			for (int i = 0; i < 3; i++)
				sh[i] = dm_set_get(ddb, key[i], v, sizeof v) == 0 ? atoi(v) : dflt[i];
			dm_discovery_set_shares(sh[0], sh[1], sh[2]);
			if (!q4_listed) {
				char qp[PATH_MAX];
				dm_path(qp, sizeof qp, "keep/discovery/q4.u32");
				dm_error qe = {0};
				// the residual batch weights Q4 workloads through this list; the first start builds
				// it
				if (access(qp, F_OK) != 0 && dm_pool_q4_refresh(ddb, dm_root(), &qe) < 0)
					dm_log(DM_LOG_WARN, "discovery: Q4 list not built: %s", qe.msg);
				q4_listed = 1;
			}
		}
		dm_error de = {0};
		int rc = dm_discovery_turn(dm_root(), &de);
		if (rc == DM_ENOTSUP) {
			dm_db* db = NULL;
			if (dm_db_open(s->db_path, &db, NULL) == DM_OK) {
				dm_ctl_put(db, "notbuilt:discovery", "1");
				dm_db_close(db);
			}
			dm_log(DM_LOG_WARN, "discovery is not built");
			break;
		}
		if (rc < 0) {
			dm_log(DM_LOG_WARN, "discovery tick failed: %s", de.msg);
			struct timespec ts = {5, 0};
			nanosleep(&ts, NULL);
		}
		else {
			if (!ddb) dm_db_open(s->db_path, &ddb, NULL);
			if (ddb) dm_discovery_record(ddb, 0);
		}
	}
	// a stop keeps every search's work since its last 15-minute checkpoint
	dm_error se = {0};
	if (dm_discovery_suspend(&se) != DM_OK)
		dm_log(DM_LOG_WARN, "discovery: final checkpoint: %s", se.msg);
	if (ddb) dm_db_close(ddb);
	g_discovery_on = 0;
	return NULL;
}

static void* analysis_main(void* p) {
	dm_sched* s = ((pthread_arg*) p)->s;
	free(p);
	pthread_mutex_lock(&s->mu);
	s->used[DM_SLOT_CPU]++;
	pthread_mutex_unlock(&s->mu);
	dm_db* db = NULL;
	if (dm_db_open(s->db_path, &db, NULL) == DM_OK) {
		dm_error e = {0};
		char rows[PATH_MAX], out[PATH_MAX], ts[20];
		dm_path(rows, sizeof rows, "keep/rows");
		dm_utc(ts, dm_now());
		char rel[96];
		snprintf(rel, sizeof rel, "reports/analysis-%s.json", ts);
		dm_path(out, sizeof out, rel);
		// real and synthetic snapshots are analysed apart; with no real snapshot the real pass is
		// skipped
		int real_n = (int) dm_db_i64(
			db, 0,
			"SELECT count(*) FROM snap_stats ss JOIN snapshots sn ON sn.id=ss.snapshot JOIN "
			"binaries b ON"
			" b.id=sn.binary WHERE b.validation=0 AND sn.validation=0 AND sn.ladder IS NOT 4 AND "
			"b.domain<>'synthetic'",
			""
		);
		int syn_n = (int) dm_db_i64(
			db, 0,
			"SELECT count(*) FROM snap_stats ss JOIN snapshots sn ON sn.id=ss.snapshot JOIN "
			"binaries b ON"
			" b.id=sn.binary WHERE b.domain='synthetic' AND sn.validation=0 AND sn.ladder IS NOT 4",
			""
		);
		int syn_rc = DM_OK;
		if (syn_n > 0) {
			char sr[PATH_MAX], so[PATH_MAX], sd[PATH_MAX], rel2[96];
			dm_error se = {0};
			dm_path(sr, sizeof sr, "keep/synthetic/rows");
			// its selector files must not replace the real analysis's in reports/
			dm_path(sd, sizeof sd, "reports/synthetic");
			snprintf(rel2, sizeof rel2, "reports/synthetic/analysis-synthetic-%s.json", ts);
			dm_path(so, sizeof so, rel2);
			int src = dm_mkdir_p(sd, &se);
			if (src == DM_OK) src = dm_analysis_inputs_synthetic(db, &se);
			if (src == DM_OK) src = dm_analysis_run(sr, so, &se);
			syn_rc = src;
			if (src < 0 && src != DM_ENOTSUP)
				dm_log(DM_LOG_WARN, "synthetic analysis failed: %s", se.msg);
			else if (src == DM_OK)
				dm_log(DM_LOG_INFO, "synthetic analysis written to %s", so);
		}
		int rc = DM_OK;
		if (real_n > 0) {
			rc = dm_analysis_inputs(db, &e);
			if (rc == DM_OK) rc = dm_analysis_run(rows, out, &e);
		}
		else if (syn_rc == DM_ENOTSUP)
			rc = DM_ENOTSUP;
		if (rc == DM_ENOTSUP) {
			dm_ctl_put(db, "notbuilt:analysis", "1");
			dm_log(DM_LOG_WARN, "analysis is not built");
		}
		else {
			if (rc < 0) {
				dm_db_event(db, "warn", "analysis failed: %s", e.msg);
				dm_log(DM_LOG_WARN, "analysis failed: %s", e.msg);
			}
			else if (real_n > 0) {
				dm_buf js = {0};
				if (dm_read_file(out, &js, 64u << 20, NULL) == DM_OK)
					dm_db_run(
						db, "INSERT INTO analysis_runs(at, json) VALUES(?,?)", "ls", dm_now(),
						(const char*) js.p
					);
				dm_buf_free(&js);
				dm_log(DM_LOG_INFO, "analysis written to %s", out);
				char keep[PATH_MAX], mo[PATH_MAX], rel3[96];
				dm_path(keep, sizeof keep, "keep");
				snprintf(rel3, sizeof rel3, "reports/m13-%s.json", ts);
				dm_path(mo, sizeof mo, rel3);
				dm_error me = {0};
				// simulations first, priced with the previous report's cost table, so this report
				// carries them
				char prev[PATH_MAX];
				if (dm_ctl_get(db, "m13:last_report", prev, sizeof prev) == 0 &&
					access(prev, R_OK) == 0) {
					int ran, skipped, failed;
					dm_m13sim_refresh(keep, prev, &ran, &skipped, &failed, &me);
					if (ran || failed)
						dm_log(
							DM_LOG_INFO,
							"m13 simulate: %d simulated, %d under two boundaries, %d failed", ran,
							skipped, failed
						);
				}
				if (dm_m13_analysis_run(keep, mo, &me))
					dm_log(DM_LOG_WARN, "m13 report failed: %s", me.msg);
				else {
					dm_ctl_put(db, "m13:last_report", mo);
					dm_log(DM_LOG_INFO, "m13 report written to %s", mo);
				}
			}
			char b[32];
			snprintf(b, sizeof b, "%lld", (long long) dm_now());
			dm_ctl_put(db, "analysis:last_at", b);
			snprintf(
				b, sizeof b, "%lld",
				(long long) dm_db_i64(db, 0, "SELECT count(*) FROM snap_stats", "")
			);
			dm_ctl_put(db, "analysis:last_count", b);
		}
		dm_db_close(db);
	}
	pthread_mutex_lock(&s->mu);
	s->used[DM_SLOT_CPU]--;
	pthread_cond_broadcast(&s->cv);
	pthread_mutex_unlock(&s->mu);
	g_analysis_busy = 0;
	return NULL;
}

// a queued `derived pools build`, run as the engine user on its own connection and cpu slot
static void* pools_main(void* p) {
	dm_sched* s = ((pthread_arg*) p)->s;
	free(p);
	pthread_mutex_lock(&s->mu);
	s->used[DM_SLOT_CPU]++;
	pthread_mutex_unlock(&s->mu);
	dm_db* db = NULL;
	if (dm_db_open(s->db_path, &db, NULL) == DM_OK) {
		char which[16] = "all";
		dm_ctl_get(db, "pools:request", which, sizeof which);
		dm_log(DM_LOG_INFO, "pools build (%s) started", which);
		dm_error e = {0};
		int rc = dm_pools_build(db, which, &e);
		// cleared only once the build ends, so a restart in the middle resumes it
		if (!(rc && dm_stop_flag)) dm_ctl_put(db, "pools:request", "");
		if (rc)
			dm_log(DM_LOG_WARN, "pools build (%s) failed: %s", which, e.msg);
		else
			dm_log(DM_LOG_INFO, "pools build (%s) done", which);
		dm_db_close(db);
	}
	pthread_mutex_lock(&s->mu);
	s->used[DM_SLOT_CPU]--;
	pthread_cond_broadcast(&s->cv);
	pthread_mutex_unlock(&s->mu);
	g_pools_busy = 0;
	return NULL;
}

// the queued import-snapshots requests, run as the engine user on its own connection and cpu slot
static void* imports_main(void* p) {
	dm_sched* s = ((pthread_arg*) p)->s;
	free(p);
	pthread_mutex_lock(&s->mu);
	s->used[DM_SLOT_CPU]++;
	pthread_mutex_unlock(&s->mu);
	dm_db* db = NULL;
	if (dm_db_open(s->db_path, &db, NULL) == DM_OK) {
		dm_import_pending(db);
		dm_retag_pending(db);
		dm_db_close(db);
	}
	pthread_mutex_lock(&s->mu);
	s->used[DM_SLOT_CPU]--;
	pthread_cond_broadcast(&s->cv);
	pthread_mutex_unlock(&s->mu);
	g_imports_busy = 0;
	return NULL;
}

static void spawn_thread(void* (*fn)(void*), dm_sched* s) {
	pthread_arg* a = malloc(sizeof *a);
	if (!a) return;
	a->s = s;
	pthread_t th;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&th, &at, fn, a) != 0) free(a);
	pthread_attr_destroy(&at);
}

// #endregion

// #region daemon

static void write_flags(dm_db* db) {
	char path[PATH_MAX];
	dm_buf b = {0};
	dm_buf_printf(&b, "# mirror of the control table, rewritten every heartbeat\n");
	sqlite3_stmt* st;
	if (sqlite3_prepare_v2(
			db->h, "SELECT k, v FROM control WHERE k LIKE 'pause:%' OR k='stop' ORDER BY k", -1,
			&st, NULL
		) == SQLITE_OK) {
		while (sqlite3_step(st) == SQLITE_ROW)
			dm_buf_printf(&b, "%s=%s\n", sqlite3_column_text(st, 0), sqlite3_column_text(st, 1));
		sqlite3_finalize(st);
	}
	if (dm_path(path, sizeof path, "ctl/flags.txt") == DM_OK) dm_write_file(path, b.p, b.n, NULL);
	dm_buf_free(&b);
}

static void update_rates(dm_db* db, double dt) {
	static int64_t prev[32];
	static double ewma[32];
	static int init;
	const char* const* names;
	int n = dm_stage_names(&names);
	for (int i = 0; i < n && i < 32; i++) {
		dm_counts c;
		dm_stage_counts(db, names[i], &c);
		if (init) {
			double rate = (double) (c.done - prev[i]) * 3600.0 / dt;
			ewma[i] = ewma[i] == 0 ? rate : 0.3 * rate + 0.7 * ewma[i];
			char k[64], v[32];
			snprintf(k, sizeof k, "rate:%s", names[i]);
			snprintf(v, sizeof v, "%.2f", ewma[i]);
			dm_ctl_put(db, k, v);
		}
		prev[i] = c.done;
	}
	init = 1;
}

static int shards_outstanding(dm_db* db, int run) {
	return (int) dm_db_i64(
		db, 0, "SELECT count(*) FROM shards WHERE run=? AND status IN ('open','sealed','running')",
		"i", run
	);
}

static void check_archive(dm_db* db, dm_sched* s) {
	char k[64];
	snprintf(k, sizeof k, "archive:%d", s->run_id);
	char v[32];
	if (dm_ctl_get(db, k, v, sizeof v) != 0) return;
	dm_shard_flush(db, &s->cfg, s->run_id, 1);
	dm_pack_tick(db, &s->cfg, 1);
	if (dm_sched_active(s) == 0 && shards_outstanding(db, s->run_id) == 0) {
		dm_db_run(db, "UPDATE runs SET archived=1 WHERE id=?", "i", s->run_id);
		dm_ctl_del(db, k);
		dm_log(DM_LOG_INFO, "run %d archived", s->run_id);
	}
}

static void queue_readme(dm_db* db, int run) {
	char v[8];
	if (dm_ctl_get(db, "readme:uploaded", v, sizeof v) == 0 && strcmp(v, "1") == 0) return;
	char path[PATH_MAX];
	dm_error e;
	snprintf(path, sizeof path, "%s/out/README-v%d.md", dm_spool_root(), DM_SCHEMA);
	const char* t = dm_readme_text();
	if (dm_write_file(path, t, strlen(t), &e) == DM_OK &&
		dm_shard_add_file(db, "readme", run, path, "derived/v1/README.md", &e) == DM_OK)
		dm_ctl_put(db, "readme:uploaded", "1");
	else
		dm_log(DM_LOG_WARN, "readme not queued: %s", e.msg);
}

static void recover_all(dm_db* db) {
	int n = dm_lease_recover(db, "sources", "pending", 1);
	n += dm_lease_recover(db, "items", "pending", 1);
	n += dm_lease_recover(db, "jobs", "pending", 1);
	n += dm_lease_recover(db, "shards", "sealed", 1);
	if (n) dm_log(DM_LOG_WARN, "recovered %d leases from a previous run", n);
	dm_shard_recover(db);
}

static void expire_leases(dm_db* db) {
	int n = dm_lease_recover(db, "sources", "pending", 0);
	n += dm_lease_recover(db, "items", "pending", 0);
	n += dm_lease_recover(db, "jobs", "pending", 0);
	n += dm_lease_recover(db, "shards", "sealed", 0);
	if (n) dm_log(DM_LOG_WARN, "%d leases expired and went back to pending", n);
}

static void drain_uploads(dm_sched* s, dm_db* db, double budget) {
	if (!getenv("CLOUDFLARE_R2_KEY_ID")) {
		dm_log(
			DM_LOG_WARN, "no R2 credentials in the environment; sealed shards stay in the spool"
		);
		return;
	}
	if (budget < 5) {
		dm_log(
			DM_LOG_INFO,
			"no time left to drain uploads; sealed shards stay queued for the next start"
		);
		return;
	}
	snprintf(s->only, sizeof s->only, "upload");
	s->stop = 0;
	double end = dm_mono() + budget;
	for (;;) {
		int started = dm_sched_tick(s, db);
		dm_sched_wait_idle(s, 1);
		if (started == 0 && dm_sched_active(s) == 0) break;
		if (dm_mono() > end) {
			dm_log(
				DM_LOG_WARN, "upload drain stopped after %.0f s; sealed shards stay queued", budget
			);
			dm_run_killall(SIGTERM);
			dm_sched_wait_idle(s, 5);
			break;
		}
	}
	s->stop = 1;
}

// the wasmtime every dyn and profile run mounts; its version is provenance for their results
static void record_wasmtime(dm_db* db) {
	const char* home = getenv("HOME");
	char wt[PATH_MAX], v[128] = "unknown";
	snprintf(wt, sizeof wt, "%s/.wasmtime/bin/wasmtime", home ? home : "");
	const char* av[] = {wt, "--version", NULL};
	dm_buf out = {0};
	dm_run_opts o = {0};
	o.argv = (char* const*) av, o.out = &out, o.out_cap = 256, o.stderr_path = "/dev/null";
	o.timeout_ms = 10000;
	int st = 0;
	dm_error e;
	if (dm_run_argv(&o, &st, &e) == DM_OK && st == 0 && out.n) {
		size_t n = out.n < sizeof v - 1 ? out.n : sizeof v - 1;
		memcpy(v, out.p, n);
		v[n] = 0;
		v[strcspn(v, "\r\n")] = 0;
	}
	dm_buf_free(&out);
	dm_ctl_put(db, "toolchain:wasmtime", v);
	dm_log(DM_LOG_INFO, "wasmtime: %s", v);
}

int dm_daemon_run(int foreground) {
	dm_error err;
	char pidp[PATH_MAX], dbp[PATH_MAX];
	dm_path(pidp, sizeof pidp, "state/daemon.pid");
	dm_path(dbp, sizeof dbp, "state/engine.db");
	int pfd = open(pidp, O_RDWR | O_CREAT | O_CLOEXEC, 0664);
	if (pfd < 0) {
		fprintf(stderr, "cannot open %s: %s\n", pidp, strerror(errno));
		return 1;
	}
	if (flock(pfd, LOCK_EX | LOCK_NB) != 0) {
		char b[32] = "";
		if (pread(pfd, b, sizeof b - 1, 0) < 0) b[0] = 0;
		fprintf(stderr, "a daemon is already running (pid %s)\n", b);
		return 1;
	}
	if (ftruncate(pfd, 0) != 0) {
	}
	char pb[32];
	int pl = snprintf(pb, sizeof pb, "%d\n", (int) getpid());
	if (pwrite(pfd, pb, (size_t) pl, 0) < 0) {
	}
	dm_log_set_stderr(foreground);

	struct sigaction sa = {0};
	sa.sa_handler = on_term;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	signal(SIGHUP, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);

	dm_db* db;
	if (dm_db_open(dbp, &db, &err)) {
		fprintf(stderr, "db: %s\n", err.msg);
		return 1;
	}
	// before any thread: localtime_r reads TZ, and setenv is not thread-safe
	dm_tz_init(db);
	dm_sched* s = dm_sched_new(dbp);
	dm_sched_register_defaults(s);
	recover_all(db);

	const char* clear[] = {"stop", "restart", NULL};
	for (int i = 0; clear[i]; i++) dm_ctl_del(db, clear[i]);
	dm_db_run(db, "DELETE FROM control WHERE k LIKE 'notbuilt:%'", "");
	if (dm_db_i64(db, 0, "SELECT count(*) FROM runs", "") == 0) {
		dm_db_run(db, "INSERT INTO runs(label, started) VALUES('default', ?)", "l", dm_now());
		char b[16];
		snprintf(b, sizeof b, "%lld", (long long) dm_db_last_id(db));
		dm_ctl_put(db, "run", b);
	}
	s->run_id = (int) dm_ctl_i64(db, "run", dm_db_i64(db, 1, "SELECT max(id) FROM runs", ""));
	char b[32];
	snprintf(b, sizeof b, "%d", (int) getpid());
	dm_ctl_put(db, "daemon:pid", b);
	snprintf(b, sizeof b, "%lld", (long long) dm_now());
	dm_ctl_put(db, "daemon:started", b);
	dm_ctl_put(db, "daemon:state", "running");
	queue_readme(db, s->run_id);
	dm_log(DM_LOG_INFO, "daemon started pid=%d run=%d", (int) getpid(), s->run_id);
	record_wasmtime(db);
	int stale = dm_dyn_kill_stale("docker", (long) getpid());
	if (stale > 0) dm_log(DM_LOG_INFO, "killed %d dyn containers left by an earlier daemon", stale);

	dm_gov gov;
	dm_gov_init(&gov);
	double t_tick = 0, t_gov = 0, t_hb = 0, t_exp = 0, t_min = 0, t_reap = 0, t_flush = 0;
	double t_up = dm_mono();
	int stop_req = 0;
	for (;;) {
		double now = dm_mono();
		stop_req = (int) dm_ctl_i64(db, "stop", 0);
		if (g_term && !stop_req) stop_req = 1;
		if (stop_req) break;
		// a finished job frees a slot: claim again within 0.1 s instead of at the next whole second
		int woke = now - t_tick >= 0.1 && take_wake(s);
		if (now - t_tick >= 1.0 || woke) {
			t_tick = now;
			int run_now = (int) dm_ctl_i64(db, "run", s->run_id);
			if (run_now != s->run_id) {
				dm_shard_flush(db, &s->cfg, s->run_id, 1);
				dm_pack_tick(db, &s->cfg, 1);
				dm_log(DM_LOG_INFO, "run %d -> %d", s->run_id, run_now);
				s->run_id = run_now;
			}
			dm_sched_tick(s, db);
			if (now - t_flush >= 0.25) {
				t_flush = now;
				dm_shard_flush(db, &s->cfg, s->run_id, 0);
			}
			dm_pack_tick(db, &s->cfg, 0);
			if (!g_discovery_on && s->cfg.gpu && !g_discovery_stop) {
				char v[8];
				if (dm_ctl_get(db, "notbuilt:discovery", v, sizeof v) != 0) {
					g_discovery_on = 1;
					spawn_thread(discovery_main, s);
				}
			}
		}
		if (now - t_gov >= 2.0) {
			t_gov = now;
			dm_gov_in in;
			int active = dm_sched_active(s);
			dm_gov_sample(
				&in, dm_root(), active,
				dm_sched_own_rate(
					&s->cfg, dm_sched_slots_used(s, DM_SLOT_FETCH),
					dm_sched_slots_used(s, DM_SLOT_UPLOAD), dm_restore_active()
				),
				dm_sched_own_lock_held(s) || dm_restore_lock_held()
			);
			dm_restore_set_rate(s->cfg.net_rate);
			in.spool_bytes = dm_spool_size(db);
			unsigned old = gov.mask;
			unsigned mask = dm_gov_eval(&gov, &in, &s->cfg);
			dm_sched_set_gov_mask(s, mask);
			dm_gov_store(&gov, db);
			if (mask != old) dm_log(DM_LOG_WARN, "governor mask %u -> %u", old, mask);
		}
		if (now - t_hb >= 5.0) {
			t_hb = now;
			snprintf(b, sizeof b, "%lld", (long long) dm_now());
			dm_ctl_put(db, "daemon:hb", b);
			write_flags(db);
		}
		if (now - t_exp >= 30.0) {
			t_exp = now;
			dm_sched_renew_leases(s, db, DM_LEASE_TTL);
			expire_leases(db);
		}
		if (now - t_min >= 60.0) {
			double dt = t_min == 0 ? 60.0 : now - t_min;
			t_min = now;
			update_rates(db, dt);
			dm_checkpoint_tick(db, s->run_id, dm_uptime_advance(db, s->run_id, now - t_up));
			t_up = now;
			dm_cover_pass(db);
			check_archive(db, s);
			char last[32];
			int64_t last_at =
				dm_ctl_get(db, "analysis:last_at", last, sizeof last) ? 0 : atoll(last);
			int64_t snaps = dm_db_i64(db, 0, "SELECT count(*) FROM snap_stats", "");
			int64_t last_n = dm_ctl_i64(db, "analysis:last_count", 0);
			char nb[8];
			if (!g_analysis_busy && dm_ctl_get(db, "notbuilt:analysis", nb, sizeof nb) != 0 &&
				!(gov.mask & DM_PAUSE_CPU) &&
				(dm_now() - last_at >= s->cfg.analysis_every || snaps - last_n >= 500) &&
				snaps > 0) {
				g_analysis_busy = 1;
				spawn_thread(analysis_main, s);
			}
			char preq[16] = "";
			if (!g_pools_busy && dm_ctl_get(db, "pools:request", preq, sizeof preq) == 0 &&
				preq[0]) {
				g_pools_busy = 1;
				spawn_thread(pools_main, s);
			}
			if (!g_imports_busy && dm_db_i64(
									   db, 0,
									   "SELECT count(*) FROM control WHERE k LIKE 'import:req:%'"
									   " OR k LIKE 'retag:req:%'",
									   ""
								   )) {
				g_imports_busy = 1;
				spawn_thread(imports_main, s);
			}
		}
		// a full spool is the reason to reap now: with the spool tripped the pass runs every minute
		int spool_full = 0;
		for (int i = 0; i < gov.ntrips; i++)
			if (strcmp(gov.trips[i].name, "spool") == 0) spool_full = 1;
		int reap_every = strcmp(s->cfg.reap_mode, "on") == 0 || spool_full ? 60 : 900;
		if (now - t_reap >= reap_every) {
			t_reap = now;
			dm_reap_stats rs;
			if (strcmp(s->cfg.reap_mode, "off") != 0) dm_reap_pass(db, 0, &rs, &err);
		}
		pthread_mutex_lock(&s->mu);
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_nsec += 250 * 1000 * 1000;
		if (ts.tv_nsec >= 1000000000L) ts.tv_sec++, ts.tv_nsec -= 1000000000L;
		pthread_cond_timedwait(&s->cv, &s->mu, &ts);
		pthread_mutex_unlock(&s->mu);
	}

	g_discovery_stop = 1;
	if (stop_req >= 2) {
		dm_log(DM_LOG_WARN, "stop --now: killing subprocesses, leases recover at the next start");
		dm_run_killall(SIGKILL);
		dm_ctl_put(db, "daemon:state", "stopped (now)");
		dm_ctl_del(db, "stop");
		_exit(0);
	}
	dm_log(DM_LOG_INFO, "graceful stop: waiting for in-flight jobs");
	dm_ctl_put(db, "daemon:state", "stopping");
	dm_sched_set_stop(s, 1);
	// one budget for the whole stop, inside systemd's default 90 s stop timeout: in-flight jobs get
	// 45 s, then their subprocesses are ended and the jobs go back to pending; uploads get what is
	// left
	double t_stop = dm_mono(), end = t_stop + STOP_INFLIGHT_S;
	double hb = 0;
	int idle = 0;
	while (!(idle = dm_sched_wait_idle(s, 1)) && dm_mono() < end) {
		if (dm_ctl_i64(db, "stop", 1) >= 2) {
			dm_run_killall(SIGKILL);
			dm_ctl_put(db, "daemon:state", "stopped (now)");
			dm_ctl_del(db, "stop");
			_exit(0);
		}
		if (dm_mono() - hb > 5) {
			hb = dm_mono();
			snprintf(b, sizeof b, "%lld", (long long) dm_now());
			dm_ctl_put(db, "daemon:hb", b);
			dm_sched_renew_leases(s, db, DM_LEASE_TTL);
		}
	}
	if (!idle) {
		dm_log(
			DM_LOG_WARN, "graceful stop: jobs still running after %d s; ending their subprocesses",
			STOP_INFLIGHT_S
		);
		dm_run_killall(SIGTERM);
		if (!dm_sched_wait_idle(s, 10)) {
			dm_run_killall(SIGKILL);
			dm_sched_wait_idle(s, 3);
		}
	}
	dm_shard_flush(db, &s->cfg, s->run_id, 1);
	dm_pack_tick(db, &s->cfg, 1);
	drain_uploads(s, db, t_stop + STOP_BUDGET_S - dm_mono());
	int code = dm_daemon_exit_code(db);
	dm_log(DM_LOG_INFO, "daemon stopped%s", code ? " for a restart (exit 75)" : "");
	dm_db_close(db);
	return code;
}

// a restart exits non-zero so systemd's Restart=on-failure starts the new binary without sudo
int dm_daemon_exit_code(dm_db* db) {
	int restart = dm_ctl_i64(db, "restart", 0) > 0;
	dm_ctl_put(db, "daemon:state", restart ? "restarting" : "stopped");
	dm_ctl_del(db, "stop");
	dm_ctl_del(db, "restart");
	return restart ? DM_EXIT_RESTART : 0;
}

// #endregion
