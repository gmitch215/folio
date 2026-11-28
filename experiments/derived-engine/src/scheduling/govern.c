#include "govern.h"
#include "util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define ALLWORK (DM_PAUSE_FETCH | DM_PAUSE_DYN | DM_PAUSE_CPU | DM_PAUSE_GPU)
#define TEMP_HOLD_S 30

void dm_gov_init(dm_gov* g) {
	memset(g, 0, sizeof *g);
}

static void trip(dm_gov* g, const char* name, unsigned mask, const char* fmt, ...)
	__attribute__((format(printf, 4, 5)));

static void trip(dm_gov* g, const char* name, unsigned mask, const char* fmt, ...) {
	if (g->ntrips >= 10) return;
	dm_trip* t = &g->trips[g->ntrips++];
	snprintf(t->name, sizeof t->name, "%s", name);
	t->mask = mask;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(t->reason, sizeof t->reason, fmt, ap);
	va_end(ap);
	g->mask |= mask;
}

static void net_check(dm_gov* g, const dm_gov_in* in, const dm_cfg* cfg) {
	if (!in->net_bytes) return;
	if (g->net_have && in->now > g->net_prev_t && in->net_bytes >= g->net_prev_b) {
		double rate = (double) (in->net_bytes - g->net_prev_b) / (in->now - g->net_prev_t);
		rate -= (double) in->own_rate;
		if (rate < 0) rate = 0;
		if (rate > (double) cfg->net_trip) {
			g->net_quiet_since = 0;
			if (g->net_hot_since == 0) g->net_hot_since = in->now;
			if (in->now - g->net_hot_since >= 10) g->net_tripped = 1;
		}
		else {
			g->net_hot_since = 0;
			if (g->net_tripped) {
				if (g->net_quiet_since == 0) g->net_quiet_since = in->now;
				if (in->now - g->net_quiet_since >= 60) {
					g->net_tripped = 0;
					g->net_quiet_since = 0;
				}
			}
		}
		if (g->net_tripped)
			trip(
				g, "net", DM_PAUSE_FETCH,
				"other traffic %.1f MB/s over %.1f MB/s (quiet 60 s to resume)", rate / 1048576.0,
				(double) cfg->net_trip / 1048576.0
			);
	}
	g->net_prev_t = in->now;
	g->net_prev_b = in->net_bytes;
	g->net_have = 1;
}

unsigned dm_gov_eval(dm_gov* g, const dm_gov_in* in, const dm_cfg* cfg) {
	g->mask = 0;
	g->ntrips = 0;
	if (in->free_root >= 0 && in->free_root < cfg->min_free_root)
		trip(
			g, "free-root", DM_PAUSE_FETCH | DM_PAUSE_DYN,
			"%lld GiB free under ROOT, need %lld GiB", (long long) (in->free_root >> 30),
			(long long) (cfg->min_free_root >> 30)
		);
	if (in->free_sys >= 0 && in->free_sys < cfg->min_free_sys)
		trip(
			g, "free-sys", DM_PAUSE_FETCH | DM_PAUSE_DYN, "%lld GiB free on /, need %lld GiB",
			(long long) (in->free_sys >> 30), (long long) (cfg->min_free_sys >> 30)
		);
	// dyn and fetch claims stop 10% below the cap: a dyn run already started still writes its
	// coredumps, and a pause at the cap would leave them nowhere to go
	if (in->spool_bytes > cfg->spool_cap - cfg->spool_cap / 10)
		trip(
			g, "spool", DM_PAUSE_FETCH | DM_PAUSE_DYN,
			"spool holds %lld GiB, claims stop at %lld GiB (cap %lld GiB)",
			(long long) (in->spool_bytes >> 30),
			(long long) ((cfg->spool_cap - cfg->spool_cap / 10) >> 30),
			(long long) (cfg->spool_cap >> 30)
		);
	// dyn containers (2 GiB each) and other projects' builds share the box's memory; the rss cap
	// below sees only the engine's own process
	if (in->mem_avail >= 0 && in->mem_avail < cfg->min_free_mem)
		trip(
			g, "free-mem", DM_PAUSE_DYN | DM_PAUSE_CPU,
			"%lld MiB of memory available, need %lld MiB", (long long) (in->mem_avail >> 20),
			(long long) (cfg->min_free_mem >> 20)
		);
	if (in->load1 - in->own_threads > cfg->load_cap)
		trip(
			g, "load", DM_PAUSE_CPU | DM_PAUSE_DYN, "load %.1f minus %d own threads is over %d",
			in->load1, in->own_threads, cfg->load_cap
		);
	net_check(g, in, cfg);
	if (in->lock_present && !in->lock_own)
		trip(g, "netlock", DM_PAUSE_BIGFETCH, "%s is held by another project", dm_net_lock_path());
	if (in->rss > cfg->mem_cap)
		g->mem_tripped = 1;
	else if (in->rss < cfg->mem_cap - (1LL << 30))
		g->mem_tripped = 0;
	if (g->mem_tripped)
		trip(
			g, "mem", ALLWORK, "engine RSS %lld MiB over cap %lld MiB (resumes 1 GiB lower)",
			(long long) (in->rss >> 20), (long long) (cfg->mem_cap >> 20)
		);
	// zen 5 boosts until Tctl reaches 95 C and holds it there, so 95 is normal load; a trip at 94
	// paused CPU work 41% of the time (2026-11-26). Held over the trip means the firmware is not
	// holding its target
	if (cfg->temp_trip > 0 && in->tctl >= 0) {
		if (in->tctl >= cfg->temp_trip) {
			if (g->temp_hot_since == 0) g->temp_hot_since = in->now;
			if (in->now - g->temp_hot_since >= TEMP_HOLD_S) g->temp_tripped = 1;
		}
		else {
			g->temp_hot_since = 0;
			if (in->tctl < cfg->temp_trip - 10) g->temp_tripped = 0;
		}
		if (g->temp_tripped)
			trip(
				g, "temp", DM_PAUSE_CPU | DM_PAUSE_DYN | DM_PAUSE_GPU,
				"CPU at %d C, trip at %d C held %d s (resumes below %d C)", in->tctl,
				cfg->temp_trip, TEMP_HOLD_S, cfg->temp_trip - 10
			);
	}
	if (in->gpu_other >= 0 && in->gpu_other > cfg->gpu_other_cap)
		trip(
			g, "gpu", DM_PAUSE_GPU, "other processes use %lld MiB of GPU memory, cap %lld MiB",
			(long long) (in->gpu_other >> 20), (long long) (cfg->gpu_other_cap >> 20)
		);
	return g->mask;
}

void dm_gov_store(const dm_gov* g, dm_db* db) {
	char v[16];
	snprintf(v, sizeof v, "%u", g->mask);
	dm_ctl_put(db, "gov:mask", v);
	dm_buf b = {0};
	for (int i = 0; i < g->ntrips; i++)
		dm_buf_printf(&b, "%s|%u|%s\n", g->trips[i].name, g->trips[i].mask, g->trips[i].reason);
	dm_ctl_put(db, "gov:trips", b.p ? (const char*) b.p : "");
	dm_buf_free(&b);
}

// #region sampling

int dm_gov_parse_default_iface(const char* text, char* iface, size_t n) {
	const char* p = strchr(text, '\n');
	while (p && *p) {
		p++;
		char name[64], dest[16];
		if (sscanf(p, "%63s %15s", name, dest) == 2 && strcmp(dest, "00000000") == 0) {
			snprintf(iface, n, "%s", name);
			return 0;
		}
		p = strchr(p, '\n');
	}
	return -1;
}

int dm_gov_parse_net_dev(const char* text, const char* iface, uint64_t* total) {
	size_t il = strlen(iface);
	for (const char* p = text; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL) {
		while (*p == ' ') p++;
		if (strncmp(p, iface, il) != 0 || p[il] != ':') continue;
		unsigned long long v[16];
		if (sscanf(
				p + il + 1, "%llu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2],
				&v[3], &v[4], &v[5], &v[6], &v[7], &v[8]
			) == 9) {
			*total = v[0] + v[8];
			return 0;
		}
	}
	return -1;
}

int64_t dm_gov_parse_gpu_mib(const char* text) {
	while (*text) {
		while (*text == ' ' || *text == '\n') text++;
		if (isdigit((unsigned char) *text)) return strtoll(text, NULL, 10);
		const char* nl = strchr(text, '\n');
		if (!nl) break;
		text = nl + 1;
	}
	return -1;
}

static int slurp(const char* path, char* out, size_t n) {
	FILE* f = fopen(path, "r");
	if (!f) return -1;
	size_t r = fread(out, 1, n - 1, f);
	out[r] = 0;
	fclose(f);
	return 0;
}

static int64_t gpu_other_bytes(void) {
	static double last;
	static int64_t cached = -1;
	double now = dm_mono();
	if (last != 0 && now - last < 30) return cached;
	last = now;
	cached = -1;
	dm_buf out = {0};
	char* total_argv[] = {
		"nvidia-smi", "--query-gpu=memory.used", "--format=csv,noheader,nounits", NULL
	};
	dm_run_opts o = {.argv = total_argv, .out = &out, .out_cap = 1 << 16, .timeout_ms = 5000};
	int st = 0;
	if (dm_run_argv(&o, &st, NULL) == DM_OK && st == 0) {
		int64_t total = dm_gov_parse_gpu_mib((const char*) out.p);
		dm_buf own = {0};
		char* own_argv[] = {
			"nvidia-smi", "--query-compute-apps=pid,used_memory", "--format=csv,noheader,nounits",
			NULL
		};
		dm_run_opts o2 = {.argv = own_argv, .out = &own, .out_cap = 1 << 16, .timeout_ms = 5000};
		int64_t mine = 0;
		if (dm_run_argv(&o2, &st, NULL) == DM_OK && st == 0 && own.p) {
			char want[32];
			snprintf(want, sizeof want, "%d,", (int) getpid());
			for (const char* l = (const char*) own.p; l && *l;
				 l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL)
				if (strncmp(l, want, strlen(want)) == 0)
					mine += strtoll(l + strlen(want), NULL, 10);
		}
		dm_buf_free(&own);
		if (total >= 0) cached = (total - mine) * (1LL << 20);
	}
	dm_buf_free(&out);
	return cached;
}

// k10temp's temp1 (Tctl), found once among /sys/class/hwmon/hwmonN
static int cpu_tctl(void) {
	static char path[96];
	static int searched;
	char buf[64];
	if (!searched) {
		searched = 1;
		for (int i = 0; i < 32; i++) {
			char np[96];
			snprintf(np, sizeof np, "/sys/class/hwmon/hwmon%d/name", i);
			if (slurp(np, buf, sizeof buf) == 0 && !strncmp(buf, "k10temp", 7)) {
				snprintf(path, sizeof path, "/sys/class/hwmon/hwmon%d/temp1_input", i);
				break;
			}
		}
	}
	if (!path[0] || slurp(path, buf, sizeof buf) != 0) return -1;
	return atoi(buf) / 1000;
}

void dm_gov_sample(
	dm_gov_in* in, const char* root, int own_threads, int64_t own_rate, int lock_own
) {
	memset(in, 0, sizeof *in);
	in->now = dm_mono();
	in->own_threads = own_threads;
	in->own_rate = own_rate;
	in->lock_own = lock_own;
	in->free_root = in->free_sys = in->mem_avail = -1;
	in->gpu_other = -1;
	in->tctl = cpu_tctl();
	struct statvfs sv;
	if (statvfs(root, &sv) == 0) in->free_root = (int64_t) sv.f_bavail * (int64_t) sv.f_frsize;
	if (statvfs("/", &sv) == 0) in->free_sys = (int64_t) sv.f_bavail * (int64_t) sv.f_frsize;
	char buf[8192];
	if (slurp("/proc/loadavg", buf, sizeof buf) == 0) in->load1 = atof(buf);
	if (slurp("/proc/self/status", buf, sizeof buf) == 0) {
		const char* p = strstr(buf, "VmRSS:");
		if (p) in->rss = strtoll(p + 6, NULL, 10) * 1024;
	}
	if (slurp("/proc/meminfo", buf, sizeof buf) == 0) {
		const char* p = strstr(buf, "MemAvailable:");
		if (p) in->mem_avail = strtoll(p + 13, NULL, 10) * 1024;
	}
	static char iface[64];
	if (!iface[0] && slurp("/proc/net/route", buf, sizeof buf) == 0)
		dm_gov_parse_default_iface(buf, iface, sizeof iface);
	if (iface[0]) {
		static char dev[16384];
		if (slurp("/proc/net/dev", dev, sizeof dev) == 0)
			dm_gov_parse_net_dev(dev, iface, &in->net_bytes);
	}
	struct stat st;
	in->lock_present = stat(dm_net_lock_path(), &st) == 0;
	in->gpu_other = gpu_other_bytes();
}

// #endregion
