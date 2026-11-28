#include "../../vendor/cjson/cJSON.h"
#include "ctl.h"
#include "safeio.h"
#include "stage.h"
#include "util.h"

#include <dirent.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* const pred_names[DM_NPRED] = {"zero",  "const", "module",  "temporal", "tdelta",
												 "match", "lut",   "stride1", "stridec",  "up",
												 "med",   "w32",   "w64",     "zstd1",    "raw"};

static const char* const domains[] = {
	"images",    "runtimes",  "databases",    "compression", "crypto",      "numeric",
	"documents", "games",     "os-emulators", "text",        "audio-video", "networking",
	"ml",        "dev-tools", "web-apps",     "mixed",       NULL
};

// #region bootstrap

static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;

static uint64_t rng(void) {
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 7;
	rng_state ^= rng_state << 17;
	return rng_state;
}

static int cmp_double(const void* x, const void* y) {
	double p = *(const double*) x, q = *(const double*) y;
	return p < q ? -1 : p > q;
}

// ratio of sums over families resampled with replacement; fixed seed so a rerun gives the same
// interval
static void bootstrap_ratio(
	const double* num, const double* den, size_t n, int draws, double* lo, double* hi, double* point
) {
	double sn = 0, sd = 0;
	for (size_t i = 0; i < n; i++) sn += num[i], sd += den[i];
	*point = sd > 0 ? sn / sd : 0;
	*lo = *hi = *point;
	if (n < 2 || sd <= 0) return;
	double* r = malloc((size_t) draws * sizeof *r);
	if (!r) return;
	rng_state = 0x9e3779b97f4a7c15ULL;
	for (int d = 0; d < draws; d++) {
		double a = 0, b = 0;
		for (size_t k = 0; k < n; k++) {
			size_t i = (size_t) (rng() % n);
			a += num[i];
			b += den[i];
		}
		r[d] = b > 0 ? a / b : 0;
	}
	qsort(r, (size_t) draws, sizeof *r, cmp_double);
	*lo = r[(int) (0.025 * draws)];
	*hi = r[(int) (0.975 * draws)];
	free(r);
}

typedef struct {
	double *a, *b;
	size_t n, cap;
} pairs;

static int pairs_put(pairs* p, double a, double b) {
	if (p->n == p->cap) {
		p->cap = p->cap ? p->cap * 2 : 1024;
		p->a = realloc(p->a, p->cap * sizeof *p->a);
		p->b = realloc(p->b, p->cap * sizeof *p->b);
		if (!p->a || !p->b) return 1;
	}
	p->a[p->n] = a;
	p->b[p->n] = b;
	p->n++;
	return 0;
}

static int pairs_cb(void* u, sqlite3_stmt* st) {
	return pairs_put(u, sqlite3_column_double(st, 0), sqlite3_column_double(st, 1));
}

// #endregion

// #region sections

static int line_cb(void* u, sqlite3_stmt* st) {
	dm_buf* o = u;
	int n = sqlite3_column_count(st);
	dm_buf_printf(o, "- ");
	for (int i = 0; i < n; i++) {
		const char* t = (const char*) sqlite3_column_text(st, i);
		dm_buf_printf(o, "%s%s", i ? " | " : "", t ? t : "-");
	}
	dm_buf_printf(o, "\n");
	return 0;
}

// a family whose priced members disagree on split stays out of the frozen test (families.mixed)
#define FROZEN_FILTER " AND (b.split<>2 OR b.family NOT IN (SELECT id FROM families WHERE mixed=1))"

// exp(Shannon entropy) of the group sizes the query returns in column 0 (one row per family); also
// the number of groups, units and the largest group's share when asked
static double effective(dm_db* db, const char* sql, int64_t* groups, int64_t* units, double* top) {
	pairs p = {0};
	dm_db_each(db, sql, "", pairs_cb, &p);
	double tot = 0, h = 0, max = 0;
	for (size_t i = 0; i < p.n; i++) {
		tot += p.a[i];
		if (p.a[i] > max) max = p.a[i];
	}
	for (size_t i = 0; i < p.n; i++)
		if (p.a[i] > 0) h -= (p.a[i] / tot) * log(p.a[i] / tot);
	if (groups) *groups = (int64_t) p.n;
	if (units) *units = (int64_t) tot;
	if (top) *top = tot > 0 ? max / tot : 0;
	free(p.a);
	free(p.b);
	return p.n ? exp(h) : 0;
}

// item 8: how many families each population really spans; every unit counts once
static void mdiversity(dm_db* db, dm_buf* o) {
	static const char* const rows[][2] = {
		{"static binaries (corpus, by binary family)",
		 "SELECT count(*), 0 FROM binaries WHERE validation=0 AND domain<>'synthetic'"
		 " AND family IS NOT NULL GROUP BY family"},
		{"Q3+ corpus dyn runs (by binary family)",
		 "SELECT count(*), 0 FROM runs_dyn r JOIN binaries b ON b.id=r.binary WHERE r.q>=3"
		 " AND r.input NOT LIKE 'adapt:%' AND b.validation=0 AND b.domain<>'synthetic'"
		 " AND b.family IS NOT NULL GROUP BY b.family"},
		{"Q4 workloads (by workload family)",
		 "SELECT count(*), 0 FROM workloads WHERE q>=4 GROUP BY wfamily"},
		{"Q4 workloads (by binary family)",
		 "SELECT count(*), 0 FROM workloads w JOIN binaries b ON b.id=w.binary WHERE w.q>=4"
		 " AND b.family IS NOT NULL GROUP BY b.family"},
		{"discovery sample pool (by binary family)",
		 "SELECT count(*), 0 FROM sample_pool WHERE family IS NOT NULL GROUP BY family"},
		{"M13 corpus profiles (by binary family)",
		 "SELECT count(*), 0 FROM jobs j JOIN binaries b ON b.id=j.ref WHERE j.stage='profile'"
		 " AND j.status='done' AND b.family IS NOT NULL GROUP BY b.family"},
		{"M13 adapter profiles (by workload family)",
		 "SELECT count(*), 0 FROM workloads WHERE profile=1 AND ok=1 GROUP BY wfamily"}
	};
	dm_buf_printf(
		o, "## Effective family diversity\n\n"
		   "exp(Shannon entropy) of family sizes; each unit counts once\n\n"
		   "| population | units | families | effective | largest family |\n"
		   "| --- | --- | --- | --- | --- |\n"
	);
	for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
		int64_t g = 0, u = 0;
		double top = 0, eff = effective(db, rows[i][1], &g, &u, &top);
		dm_buf_printf(
			o, "| %s | %lld | %lld | %.1f | %.1f%% |\n", rows[i][0], (long long) u, (long long) g,
			eff, 100 * top
		);
	}
	dm_buf_printf(o, "\n");
}

static void m10(dm_db* db, dm_buf* o) {
	int64_t hashes = dm_db_i64(
		db, 0, "SELECT count(*) FROM binaries WHERE validation=0 AND domain<>'synthetic'", ""
	);
	int64_t enough = dm_db_i64(
		db, 0,
		"SELECT count(*) FROM binaries WHERE validation=0 AND domain<>'synthetic' AND near_dup_of "
		"IS NULL AND parse_ok=1",
		""
	);
	int64_t fams = dm_db_i64(
		db, 0,
		"SELECT count(DISTINCT family) FROM binaries WHERE validation=0 AND domain<>'synthetic' "
		"AND family IS NOT NULL",
		""
	);
	int64_t execf = dm_db_i64(
		db, 0,
		"SELECT count(DISTINCT family) FROM binaries WHERE validation=0 AND domain<>'synthetic' "
		"AND runnable=1 AND family IS NOT NULL",
		""
	);
	double eff = effective(
		db,
		"SELECT count(*), 0 FROM binaries WHERE validation=0"
		" AND domain<>'synthetic' AND family IS NOT NULL GROUP BY family",
		NULL, NULL, NULL
	);
	dm_buf_printf(o, "## M10 breadth\n\n");
	dm_buf_printf(
		o,
		"distinct hashes %lld; distinct-enough %lld (target 100000, %s); families %lld "
		"(target 5000, %s); effective families %.1f; executable families %lld (target 500, %s)\n\n",
		(long long) hashes, (long long) enough, enough >= 100000 ? "met" : "not met",
		(long long) fams, fams >= 5000 ? "met" : "not met", eff, (long long) execf,
		execf >= 500 ? "met" : "not met"
	);
	int64_t val =
		dm_db_i64(db, 0, "SELECT count(*) FROM binaries WHERE validation=1 AND size>0", "");
	dm_buf_printf(
		o, "validation corpus (reported apart, never trained on): %lld binaries\n", (long long) val
	);
	int64_t syn = dm_db_i64(db, 0, "SELECT count(*) FROM binaries WHERE domain='synthetic'", "");
	int64_t syn_snaps = dm_db_i64(
		db, 0,
		"SELECT count(*) FROM snapshots sn JOIN binaries b ON b.id=sn.binary WHERE "
		"b.domain='synthetic'"
		" AND sn.status='priced' AND sn.ladder IS NOT 4",
		""
	);
	dm_buf_printf(
		o,
		"synthetic modules (known-answer, never counted as breadth): %lld binaries, %lld priced "
		"snapshots\n",
		(long long) syn, (long long) syn_snaps
	);
	int64_t inits = dm_db_i64(
		db, 0,
		"SELECT count(*) FROM snapshots sn JOIN binaries b ON b.id=sn.binary WHERE sn.ladder=4 AND"
		" sn.status='priced' AND b.validation=0 AND b.domain<>'synthetic'",
		""
	);
	dm_buf_printf(
		o, "instantiate images priced (real binaries, rows flagged DM_ROW_INIT): %lld\n",
		(long long) inits
	);
	if (val) {
		dm_buf_printf(o, "validation toolchains (hashes | runnable | parse failures):\n");
		dm_db_each(
			db,
			"SELECT COALESCE(toolchain,'pending'), count(*), SUM(runnable=1), SUM(parse_ok=0) FROM "
			"binaries"
			" WHERE validation=1 AND size>0 GROUP BY 1 ORDER BY 2 DESC",
			"", line_cb, o
		);
	}
	dm_buf_printf(o, "\n");
	dm_buf_printf(o, "Domains (distinct hashes):\n");
	for (int i = 0; domains[i]; i++) {
		int64_t n = dm_db_i64(
			db, 0,
			"SELECT count(*) FROM binaries WHERE validation=0 AND domain<>'synthetic' AND domain=?",
			"s", domains[i]
		);
		dm_buf_printf(o, "- %s: %lld%s\n", domains[i], (long long) n, n ? "" : " (missing)");
	}
	dm_buf_printf(o, "\nToolchains (hashes | distinct-enough | runnable):\n");
	dm_db_each(
		db,
		"SELECT COALESCE(toolchain,'pending'), count(*), SUM(near_dup_of IS NULL), SUM(runnable=1) "
		"FROM binaries"
		" WHERE validation=0 AND domain<>'synthetic' GROUP BY 1 ORDER BY 2 DESC",
		"", line_cb, o
	);
	dm_buf_printf(o, "\n");
}

// workload quality: what the executed binaries did, by Q level
static void mq(dm_db* db, dm_buf* o) {
	dm_qcfg qc;
	dm_qcfg_load(db, &qc);
	dm_buf_printf(o, "## Workload quality (Q)\n\n");
	dm_buf_printf(
		o,
		"Q0 static only; Q1 instantiate image only; Q2 a run with a snapshot short of Q3 (startup "
		"path when it exited "
		"under %llu fuel or changed under %u pages); Q3 (Q3-F) at least %llu fuel and %u changed "
		"pages; Q4 checked adapter "
		"workloads (adapter section; never mixed into these lines); Q5 imported chains. Cut-offs "
		"are settings; `requalify` "
		"recomputes the levels.\n\n",
		(unsigned long long) qc.q2_fuel, qc.q2_pages, (unsigned long long) qc.q3_fuel, qc.q3_pages
	);
	dm_buf_printf(
		o, "Real corpus, by Q (executable families, executable binaries and all binaries count "
		   "every split; priced snapshots and M3 oracle/raw leave the test split out):\n"
	);
	int64_t head_f = 0, head_s = 0;
	for (int q = 0; q <= 5; q++) {
		int64_t fams = dm_db_i64(
			db, 0,
			"SELECT count(DISTINCT family) FROM binaries WHERE validation=0 AND"
			" domain<>'synthetic' AND runnable=1 AND family IS NOT NULL AND COALESCE(q,0)=?",
			"i", q
		);
		int64_t exb = dm_db_i64(
			db, 0,
			"SELECT count(*) FROM binaries WHERE validation=0 AND domain<>'synthetic' AND"
			" runnable=1 AND COALESCE(q,0)=?",
			"i", q
		);
		int64_t all = dm_db_i64(
			db, 0,
			"SELECT count(*) FROM binaries WHERE validation=0 AND domain<>'synthetic' AND"
			" COALESCE(q,0)=?",
			"i", q
		);
		int64_t snaps = dm_db_i64(
			db, 0,
			"SELECT count(*) FROM snapshots sn JOIN binaries b ON b.id=sn.binary WHERE"
			" b.validation=0 AND sn.validation=0 AND b.domain<>'synthetic' AND sn.status='priced' "
			"AND sn.ladder IS NOT 4"
			" AND sn.ladder IS NOT 5 AND sn.ladder IS NOT 6 AND b.split IS NOT 2 AND "
			"COALESCE(b.q,0)=?",
			"i", q
		);
		double orc = 0, raw = 0;
		pairs pp = {0};
		dm_db_each(
			db,
			"SELECT SUM(json_extract(ss.json,'$.cost_oracle')), "
			"SUM(json_extract(ss.json,'$.raw_bytes')) FROM"
			" snap_stats ss JOIN snapshots sn ON sn.id=ss.snapshot JOIN binaries b ON "
			"b.id=sn.binary WHERE b.validation=0"
			" AND sn.validation=0 AND b.domain<>'synthetic' AND sn.ladder IS NOT 4 AND sn.ladder "
			"IS NOT 5 AND sn.ladder IS NOT 6 AND b.split<>2"
			" AND COALESCE(b.q,0)=?",
			"i", pairs_cb, &pp, q
		);
		if (pp.n) orc = pp.a[0], raw = pp.b[0];
		free(pp.a);
		free(pp.b);
		if (raw > 0)
			dm_buf_printf(
				o, "- Q%d: %lld | %lld | %lld | %lld | %.4f\n", q, (long long) fams,
				(long long) exb, (long long) all, (long long) snaps, orc / raw
			);
		else
			dm_buf_printf(
				o, "- Q%d: %lld | %lld | %lld | %lld | no snapshots\n", q, (long long) fams,
				(long long) exb, (long long) all, (long long) snaps
			);
		if (q >= 3) head_f += fams, head_s += snaps;
	}
	int64_t startup = dm_db_i64(
		db, 0,
		"SELECT COALESCE(SUM((exited=1 AND fuel_hi<?1) OR (pages_changed>=0 AND"
		" pages_changed<?2)),0) FROM runs_dyn WHERE q=2 AND binary NOT IN (SELECT id FROM binaries "
		"WHERE domain='synthetic')",
		"li", (int64_t) qc.q2_fuel, (int) qc.q2_pages
	);
	int64_t q2runs = dm_db_i64(
		db, 0,
		"SELECT count(*) FROM runs_dyn WHERE q=2 AND binary NOT IN (SELECT id FROM"
		" binaries WHERE domain='synthetic')",
		""
	);
	dm_buf_printf(
		o, "Q2 runs: %lld, of which %lld are startup paths and %lld lie between Q2 and Q3.\n",
		(long long) q2runs, (long long) startup, (long long) (q2runs - startup)
	);
	dm_buf_printf(
		o, "Headline figures (Q3 and above): %lld executable families, %lld priced snapshots.\n\n",
		(long long) head_f, (long long) head_s
	);
	dm_buf_printf(o, "Validation group, by Q (binaries | priced snapshots):\n");
	for (int q = 0; q <= 5; q++) {
		int64_t bins = dm_db_i64(
			db, 0,
			"SELECT count(*) FROM binaries WHERE validation=1 AND size>0 AND COALESCE(q,0)=?", "i",
			q
		);
		int64_t snaps = dm_db_i64(
			db, 0,
			"SELECT count(*) FROM snapshots sn JOIN binaries b ON b.id=sn.binary WHERE"
			" (b.validation=1 OR sn.validation=1) AND b.size>0 AND sn.status='priced' AND "
			"sn.ladder IS NOT 4"
			" AND sn.ladder IS NOT 6 AND COALESCE(b.q,0)=?",
			"i", q
		);
		if (bins || snaps)
			dm_buf_printf(o, "- Q%d: %lld | %lld\n", q, (long long) bins, (long long) snaps);
	}
	dm_buf_printf(o, "\n");
}

// adapter workloads: families counted by what they ran, not by binaries acquired
static void madapt(dm_db* db, dm_buf* o) {
	dm_buf_printf(o, "## Adapter workloads\n\n");
	int64_t na = dm_db_i64(db, 0, "SELECT count(*) FROM adapters", "");
	if (!na) {
		dm_buf_printf(o, "no adapters registered (`derived adapt sync`)\n\n");
		return;
	}
	dm_buf_printf(
		o, "adapters %lld; adapt jobs pending %lld, running %lld, done %lld, failed %lld\n",
		(long long) na,
		(long long) dm_db_i64(
			db, 0, "SELECT count(*) FROM jobs WHERE stage='adapt' AND status='pending'", ""
		),
		(long long) dm_db_i64(
			db, 0, "SELECT count(*) FROM jobs WHERE stage='adapt' AND status='running'", ""
		),
		(long long)
			dm_db_i64(db, 0, "SELECT count(*) FROM jobs WHERE stage='adapt' AND status='done'", ""),
		(long long) dm_db_i64(
			db, 0, "SELECT count(*) FROM jobs WHERE stage='adapt' AND status='failed'", ""
		)
	);
	int64_t q3f = dm_db_i64(
		db, 0,
		"SELECT count(DISTINCT b.family) FROM runs_dyn r JOIN binaries b ON b.id=r.binary WHERE"
		" r.q>=3 AND r.input NOT LIKE 'adapt:%' AND b.validation=0 AND b.domain<>'synthetic' AND "
		"b.family IS NOT NULL",
		""
	);
	int64_t q4w =
		dm_db_i64(db, 0, "SELECT count(DISTINCT wfamily) FROM workloads WHERE ok=1 AND q>=4", "");
	int64_t q3s = dm_db_i64(db, 0, "SELECT count(*) FROM runs_dyn WHERE sem=1", "");
	int64_t meaningful = dm_db_i64(
		db, 0,
		"SELECT count(*) FROM (SELECT 'b' || b.family FROM runs_dyn r JOIN binaries b ON"
		" b.id=r.binary WHERE r.q>=3 AND r.input NOT LIKE 'adapt:%' AND b.validation=0 AND "
		"b.domain<>'synthetic' AND"
		" b.family IS NOT NULL UNION SELECT 'w' || wfamily FROM workloads WHERE ok=1 AND q>=4)",
		""
	);
	int64_t prof = dm_db_i64(
		db, 0,
		"SELECT count(*) FROM (SELECT 'b' || b.family FROM jobs j JOIN binaries b ON b.id=j.ref"
		" WHERE j.stage='profile' AND j.status='done' AND b.family IS NOT NULL UNION SELECT 'w' || "
		"wfamily FROM workloads"
		" WHERE profile=1 AND ok=1)",
		""
	);
	int64_t prod =
		dm_db_i64(
			db, 0,
			"SELECT count(DISTINCT wfamily) FROM workloads WHERE provenance='production' AND ok=1"
			" AND q>=4",
			""
		) +
		dm_db_i64(db, 0, "SELECT count(DISTINCT family) FROM binaries WHERE q=5", "");
	int64_t snaps =
		dm_db_i64(db, 0, "SELECT count(*) FROM snapshots WHERE ladder=5 AND status='priced'", "");
	// the same runs counted by the binary family of each, as the analysis counts them
	int64_t meaningful_b = dm_db_i64(
		db, 0,
		"SELECT count(*) FROM (SELECT b.family FROM runs_dyn r JOIN binaries b ON"
		" b.id=r.binary WHERE r.q>=3 AND r.input NOT LIKE 'adapt:%' AND b.validation=0 AND "
		"b.domain<>'synthetic' AND"
		" b.family IS NOT NULL UNION SELECT b.family FROM workloads w JOIN binaries b ON "
		"b.id=w.binary WHERE w.ok=1"
		" AND w.q>=4 AND b.family IS NOT NULL)",
		""
	);
	dm_buf_printf(
		o,
		"meaningfully exercised families, Q3-F binary families plus Q4 workload families, a "
		"workload "
		"family and a binary family counted apart: %lld (target 150); the same runs by binary "
		"family: %lld, "
		"because workload families that share a runtime share one binary family\n",
		(long long) meaningful, (long long) meaningful_b
	);
	dm_buf_printf(
		o,
		"Q3-F binary families %lld; Q4 workload families %lld (target 100); checked runs (Q3-S) "
		"%lld; "
		"profiled families %lld (target 100); production-fixture families %lld (target 15); priced "
		"adapter snapshots "
		"%lld\n\n",
		(long long) q3f, (long long) q4w, (long long) q3s, (long long) prof, (long long) prod,
		(long long) snaps
	);
	dm_buf_printf(
		o,
		"checks: engine-verified runs %lld, self-reported passes %lld (capped at Q2), failed or "
		"mismatched %lld; verified memory-light runs (passed, under the Q4 page cut, kept for M13 "
		"and mutation) %lld\n\n",
		(long long)
			dm_db_i64(db, 0, "SELECT count(*) FROM workloads WHERE verified=1 AND ok=1", ""),
		(long long)
			dm_db_i64(db, 0, "SELECT count(*) FROM workloads WHERE verified=0 AND ok=1", ""),
		(long long) dm_db_i64(db, 0, "SELECT count(*) FROM workloads WHERE ok=0", ""),
		(long long)
			dm_db_i64(db, 0, "SELECT count(*) FROM workloads WHERE verified=1 AND ok=1 AND q<4", "")
	);
	dm_buf_printf(
		o, "Yield by source (adapters | runs | verified | Q4 | profiled | workload families added "
		   "| most "
		   "pages changed):\n"
	);
	dm_db_each(
		db,
		"SELECT COALESCE(json_extract(a.json,'$.source'), json_extract(a.json,'$.provenance'), "
		"'unknown') src,"
		" count(DISTINCT a.id), count(w.id), COALESCE(SUM(w.verified=1 AND w.ok=1),0), "
		"COALESCE(SUM(w.q>=4),0),"
		" COALESCE(SUM(w.profile=1 AND w.ok=1),0), count(DISTINCT CASE WHEN w.q>=4 THEN w.wfamily "
		"END),"
		" COALESCE(max(w.max_changed),0) FROM adapters a LEFT JOIN workloads w ON w.adapter=a.id "
		"GROUP BY src"
		" ORDER BY 3 DESC, 1",
		"", line_cb, o
	);
	dm_buf_printf(
		o, "\nQ4 workload families by domain (target five independent codebases each):\n"
	);
	dm_db_each(
		db,
		"SELECT domain, count(DISTINCT wfamily), CASE WHEN count(DISTINCT wfamily)>=5 THEN 'met' "
		"ELSE 'not met'"
		" END FROM workloads WHERE ok=1 AND q>=4 GROUP BY domain ORDER BY 2 DESC, 1",
		"", line_cb, o
	);
	dm_buf_printf(o, "\nBy provenance and host (workload families | runs | checked runs):\n");
	dm_db_each(
		db,
		"SELECT provenance, host, count(DISTINCT wfamily), count(*), SUM(ok) FROM workloads GROUP "
		"BY 1, 2"
		" ORDER BY 3 DESC",
		"", line_cb, o
	);
	dm_buf_printf(o, "\n");
}

static void m1(dm_db* db, int frozen, int draws, dm_buf* o) {
	const char* split = frozen ? FROZEN_FILTER : " AND b.split<>2";
	char sql[800];
	dm_buf_printf(o, "## M1 instantiate-time floor\n\n");
	int64_t n = dm_db_i64(db, 0, "SELECT count(*) FROM bstat", "");
	if (!n) {
		dm_buf_printf(o, "no data yet: no static records have been written.\n\n");
		return;
	}
	snprintf(
		sql, sizeof sql,
		"SELECT SUM(s.zero_pages)*4096.0, SUM(s.init_pages)*4096.0 FROM bstat s JOIN binaries b ON"
		" b.id=s.binary WHERE b.validation=0 AND b.domain<>'synthetic' AND b.family IS NOT NULL "
		"AND s.init_pages>0%s GROUP BY b.family",
		split
	);
	pairs z = {0};
	dm_db_each(db, sql, "", pairs_cb, &z);
	double lo, hi, pt;
	bootstrap_ratio(z.a, z.b, z.n, draws, &lo, &hi, &pt);
	dm_buf_printf(
		o,
		"zero share of initial memory, byte-weighted: %.4f (95%% bootstrap over %zu families: %.4f "
		"to %.4f)\n",
		pt, z.n, lo, hi
	);
	free(z.a);
	free(z.b);
	snprintf(
		sql, sizeof sql,
		"SELECT SUM(s.data_pages)*4096.0, SUM(s.init_pages)*4096.0 FROM bstat s JOIN binaries b ON"
		" b.id=s.binary WHERE b.validation=0 AND b.domain<>'synthetic' AND b.family IS NOT NULL "
		"AND s.init_pages>0%s GROUP BY b.family",
		split
	);
	pairs d = {0};
	dm_db_each(db, sql, "", pairs_cb, &d);
	bootstrap_ratio(d.a, d.b, d.n, draws, &lo, &hi, &pt);
	dm_buf_printf(o, "data-segment share: %.4f (%.4f to %.4f)\n", pt, lo, hi);
	free(d.a);
	free(d.b);
	dm_buf_printf(
		o, "\nPer toolchain (binaries | zero pages | data pages | init pages | unplaced bytes):\n"
	);
	snprintf(
		sql, sizeof sql,
		"SELECT COALESCE(b.toolchain,'pending'), count(*), SUM(s.zero_pages), SUM(s.data_pages),"
		" SUM(s.init_pages), SUM(s.unplaced_bytes) FROM bstat s JOIN binaries b ON b.id=s.binary"
		" WHERE b.validation=0 AND b.domain<>'synthetic'%s GROUP BY 1 ORDER BY 2 DESC",
		split
	);
	dm_db_each(db, sql, "", line_cb, o);
	dm_buf_printf(o, "\n");
}

typedef struct {
	double pages, dead, raw, oracle, exact, zstd1, zstd1_live, verified, vfail;
	double best[DM_NPRED], hist[13];
	int64_t snaps;
} agg;

static void add_json(agg* a, const char* js) {
	cJSON* j = cJSON_Parse(js);
	if (!j) return;
	// schema 1 stats have one predictor fewer; they are skipped until re-priced
	if (cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(j, "best_count")) != DM_NPRED) {
		cJSON_Delete(j);
		return;
	}
#define NUM(k) (cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(j, k)))
	a->pages += NUM("pages");
	a->dead += NUM("dead_pages");
	a->raw += NUM("raw_bytes");
	a->oracle += NUM("cost_oracle");
	a->exact += NUM("cost_exact");
	a->zstd1 += NUM("cost_zstd1");
	a->zstd1_live += NUM("cost_zstd1_live");
	a->verified += NUM("verified");
	a->vfail += NUM("verify_failures");
	cJSON *b = cJSON_GetObjectItemCaseSensitive(j, "best_count"),
		  *h = cJSON_GetObjectItemCaseSensitive(j, "changed_hist");
	for (int i = 0; i < DM_NPRED; i++) a->best[i] += cJSON_GetNumberValue(cJSON_GetArrayItem(b, i));
	for (int i = 0; i < 13; i++) a->hist[i] += cJSON_GetNumberValue(cJSON_GetArrayItem(h, i));
	a->snaps++;
	cJSON_Delete(j);
}

typedef struct {
	agg a;
} aggbox;

static int agg_cb(void* u, sqlite3_stmt* st) {
	add_json(&((aggbox*) u)->a, (const char*) sqlite3_column_text(st, 0));
	return 0;
}

// corpus run snapshots only: instantiate images (ladder 4) and adapter runs (ladder 5) have their
// own tier lines, training captures (ladder 6) have their own section, and the sample, the family
// count and the bootstrap all use this one filter
#define M3_FROM                                                                                    \
	" FROM snap_stats ss JOIN snapshots sn ON sn.id=ss.snapshot JOIN binaries b ON b.id=sn.binary"
#define M3_WHERE                                                                                   \
	" WHERE b.validation=0 AND b.domain<>'synthetic' AND sn.validation=0"                          \
	" AND (sn.ladder IS NULL OR sn.ladder NOT IN (4, 5, 6))"

static void m3(dm_db* db, int frozen, int draws, dm_buf* o) {
	const char* split = frozen ? FROZEN_FILTER : " AND b.split<>2";
	char sql[900];
	dm_buf_printf(o, "## M3 M4 M5 M8 priced snapshots\n\n");
	snprintf(sql, sizeof sql, "SELECT ss.json" M3_FROM M3_WHERE "%s", split);
	aggbox* box = calloc(1, sizeof *box);
	if (!box) return;
	dm_db_each(db, sql, "", agg_cb, box);
	agg* a = &box->a;
	if (!a->snaps) {
		dm_buf_printf(o, "no data yet: no snapshot has been priced.\n\n");
		free(box);
		return;
	}
	snprintf(
		sql, sizeof sql,
		"SELECT count(DISTINCT b.family)" M3_FROM M3_WHERE " AND b.family IS NOT NULL%s", split
	);
	int64_t fams = dm_db_i64(db, 0, sql, "");
	snprintf(
		sql, sizeof sql,
		"SELECT SUM(json_extract(ss.json,'$.cost_oracle')), "
		"SUM(json_extract(ss.json,'$.raw_bytes'))" M3_FROM M3_WHERE
		" AND b.family IS NOT NULL%s GROUP BY b.family",
		split
	);
	pairs p = {0};
	dm_db_each(db, sql, "", pairs_cb, &p);
	double lo, hi, pt;
	bootstrap_ratio(p.a, p.b, p.n, draws, &lo, &hi, &pt);
	dm_buf_printf(
		o, "sample: %lld snapshots from %lld families, %.0f pages\n", (long long) a->snaps,
		(long long) fams, a->pages
	);
	dm_buf_printf(
		o, "M3 oracle bytes / raw bytes: %.4f (95%% bootstrap over families: %.4f to %.4f)\n", pt,
		lo, hi
	);
	if (a->raw > 0) {
		dm_buf_printf(
			o,
			"M3 shares of raw: zstd-1 per page %.4f; zstd-1 with dead pages 4 bytes %.4f; exact "
			"tiers %.4f; oracle %.4f\n",
			a->zstd1 / a->raw, a->zstd1_live / a->raw, a->exact / a->raw, a->oracle / a->raw
		);
		dm_buf_printf(
			o,
			"M3 selector ladders (held-out, fixed catalog) need the analysis stage: no data yet\n"
		);
	}
	dm_buf_printf(o, "M4 dead share of pages: %.4f\n", a->pages > 0 ? a->dead / a->pages : 0);
	dm_buf_printf(o, "round trip: %.0f verified, %.0f failures\n", a->verified, a->vfail);
	dm_buf_printf(o, "M5 best predictor shares of pages:");
	double tb = 0;
	for (int i = 0; i < DM_NPRED; i++) tb += a->best[i];
	for (int i = 0; i < DM_NPRED; i++)
		dm_buf_printf(o, " %s %.3f", pred_names[i], tb > 0 ? a->best[i] / tb : 0);
	dm_buf_printf(
		o,
		"\nM8 changed bytes per page (0, 1, 2-3, 4-7, ... 1024-2047, 2048-4096 last), page shares:"
	);
	double th = 0;
	for (int i = 0; i < 13; i++) th += a->hist[i];
	for (int i = 0; i < 13; i++) dm_buf_printf(o, " %.3f", th > 0 ? a->hist[i] / th : 0);
	dm_buf_printf(o, "\n\n");
	free(p.a);
	free(p.b);
	free(box);
}

// M4 per allocator: one row per (population, family, allocator) with its dead and raw bytes; corpus
// runs count binary families, adapter runs workload families
#define M4_SQL                                                                                     \
	"SELECT CASE WHEN sn.ladder=5 THEN 1 ELSE 0 END pop,"                                          \
	" CASE WHEN sn.ladder=5 THEN 'w:' || COALESCE(w.wfamily, '') ELSE 'b:' || COALESCE(b.family, " \
	"-b.id) END f,"                                                                                \
	" json_extract(ss.json,'$.alloc.family') al, SUM(json_extract(ss.json,'$.alloc.dead_bytes'))," \
	" SUM(json_extract(ss.json,'$.raw_bytes'))" M3_FROM                                            \
	" LEFT JOIN workloads w ON w.run_dyn=sn.run_dyn AND sn.ladder=5"                               \
	" WHERE b.domain<>'synthetic' AND json_extract(ss.json,'$.alloc.family') IS NOT NULL AND "     \
	"b.validation=0"                                                                               \
	" AND sn.validation=0 AND (sn.ladder IS NULL OR sn.ladder NOT IN (4, 6))%s"                    \
	" GROUP BY pop, f, al ORDER BY pop, al, f"

typedef struct {
	int pop;
	char f[64], al[32];
	double dead, raw;
} m4row;

typedef struct {
	m4row* r;
	size_t n, cap;
} m4box;

static int m4_cb(void* u, sqlite3_stmt* st) {
	m4box* b = u;
	if (b->n == b->cap) {
		size_t nc = b->cap ? b->cap * 2 : 256;
		m4row* t = realloc(b->r, nc * sizeof *t);
		if (!t) return 1;
		b->r = t;
		b->cap = nc;
	}
	m4row* x = &b->r[b->n++];
	x->pop = sqlite3_column_int(st, 0);
	snprintf(x->f, sizeof x->f, "%s", (const char*) sqlite3_column_text(st, 1));
	snprintf(x->al, sizeof x->al, "%s", (const char*) sqlite3_column_text(st, 2));
	x->dead = sqlite3_column_double(st, 3);
	x->raw = sqlite3_column_double(st, 4);
	return 0;
}

static void m4(dm_db* db, int frozen, dm_buf* o) {
	const char* split = frozen ? FROZEN_FILTER : " AND b.split<>2";
	char sql[1400];
	dm_buf_printf(o, "## M4 allocator recognition (D3)\n\n");
	snprintf(
		sql, sizeof sql,
		"SELECT count(*)" M3_FROM " WHERE b.domain<>'synthetic' AND b.validation=0 AND"
		" sn.validation=0 AND (sn.ladder IS NULL OR sn.ladder NOT IN (4, 6))%s",
		split
	);
	int64_t tot = dm_db_i64(db, 0, sql, "");
	snprintf(
		sql, sizeof sql,
		"SELECT count(*)" M3_FROM " WHERE b.domain<>'synthetic' AND b.validation=0 AND"
		" sn.validation=0 AND (sn.ladder IS NULL OR sn.ladder NOT IN (4, 6)) AND "
		"json_extract(ss.json,'$.alloc') IS NOT NULL%s",
		split
	);
	int64_t have = dm_db_i64(db, 0, sql, "");
	dm_buf_printf(
		o,
		"snapshots with an allocator record: %lld of %lld priced corpus and adapter runs, "
		"validation group"
		" excluded (older ones need `derived alloc backfill`)\n",
		(long long) have, (long long) tot
	);
	if (!have) {
		dm_buf_printf(o, "no data yet.\n\n");
		return;
	}
	snprintf(sql, sizeof sql, M4_SQL, split);
	m4box b = {0};
	dm_db_each(db, sql, "", m4_cb, &b);
	dm_buf_printf(
		o, "Recognized means a recognizer validated the heap at confidence 0.9 or more; dead share "
		   "is dead"
		   " bytes over raw bytes of the family's recognized snapshots. D3 builds hooks for an "
		   "allocator recognized"
		   " in 25%% or more of families with a median dead share of 20%% or more, and only where "
		   "the runtime can"
		   " observe its free.\n"
	);
	dm_buf_printf(
		o, "\nAddress census per recognized snapshot (mode, family | snapshots | live bytes | free "
		   "payload"
		   " bytes | meta bytes | trailing free bytes | top bytes, sums):\n"
	);
	dm_db_each(
		db,
		"SELECT COALESCE(json_extract(ss.json,'$.alloc.mode'),'-'), "
		"json_extract(ss.json,'$.alloc.family'),"
		" count(*), SUM(json_extract(ss.json,'$.alloc.live_bytes')), "
		"SUM(json_extract(ss.json,'$.alloc.dead_bytes')),"
		" SUM(json_extract(ss.json,'$.alloc.meta_bytes')), "
		"SUM(json_extract(ss.json,'$.alloc.trailing_free')),"
		" SUM(json_extract(ss.json,'$.alloc.top_bytes')) FROM snap_stats ss JOIN snapshots sn ON "
		"sn.id=ss.snapshot"
		" JOIN binaries b ON b.id=sn.binary WHERE b.validation=0 AND sn.validation=0 AND"
		" json_extract(ss.json,'$.alloc.family') IS NOT NULL AND "
		"json_extract(ss.json,'$.alloc.family')<>'none'"
		" GROUP BY 1, 2",
		"", line_cb, o
	);
	static const char* const pop_name[2] = {
		"corpus runs (binary families)", "adapter runs (workload families)"
	};
	double* sh = malloc((b.n ? b.n : 1) * sizeof *sh);
	for (int pop = 0; pop < 2 && sh; pop++) {
		size_t fams = 0;
		double traw = 0;
		for (size_t i = 0; i < b.n; i++) traw += b.r[i].pop == pop ? b.r[i].raw : 0;
		for (size_t i = 0; i < b.n; i++) {
			if (b.r[i].pop != pop) continue;
			int seen = 0;
			for (size_t k = 0; k < i && !seen; k++)
				seen = b.r[k].pop == pop && !strcmp(b.r[k].f, b.r[i].f);
			fams += !seen;
		}
		dm_buf_printf(o, "- %s: %zu families with a record\n", pop_name[pop], fams);
		for (size_t i = 0; i < b.n;) {
			if (b.r[i].pop != pop) {
				i++;
				continue;
			}
			size_t j = i, c = 0;
			double araw = 0;
			while (j < b.n && b.r[j].pop == pop && !strcmp(b.r[j].al, b.r[i].al)) {
				if (b.r[j].raw > 0) sh[c++] = b.r[j].dead / b.r[j].raw;
				araw += b.r[j].raw;
				j++;
			}
			double bshare = traw > 0 ? araw / traw : 0;
			// a family sits in every allocator row that one of its snapshots matched, and in none's
			// when another snapshot matched nothing, so the rows add to more than the family count
			if (strcmp(b.r[i].al, "none")) {
				qsort(sh, c, sizeof *sh, cmp_double);
				double med = !c ? 0 : c % 2 ? sh[c / 2] : (sh[c / 2 - 1] + sh[c / 2]) / 2;
				double rate = fams ? (double) (j - i) / (double) fams : 0;
				dm_buf_printf(
					o,
					"  - %s: recognized in %zu of %zu families with at least one recognized "
					"snapshot"
					" (%.3f); %.3f of the snapshot bytes; median dead share %.4f; D3"
					" recognition rule %s\n",
					b.r[i].al, j - i, fams, rate, bshare, med,
					rate >= 0.25 && med >= 0.20 ? "met" : "not met"
				);
			}
			else {
				dm_buf_printf(
					o,
					"  - none (no recognizer at 0.9): %zu families with at least one unrecognized"
					" snapshot; %.3f of the snapshot bytes\n",
					j - i, bshare
				);
			}
			i = j;
		}
	}
	dm_buf_printf(o, "\n");
	free(sh);
	free(b.r);
}

// M12: one file per lab run under keep/lab/runs; recall pooled over runs, the D6 lab gate at 50%
// a JSON file under ROOT, NULL when absent or unparsable
static cJSON* root_json(const char* rel) {
	char p[PATH_MAX];
	if (dm_path(p, sizeof p, rel) != DM_OK) return NULL;
	dm_buf b = {0};
	if (dm_read_file(p, &b, 16 << 20, NULL) != DM_OK) return NULL;
	cJSON* j = b.p ? cJSON_ParseWithLength((const char*) b.p, b.n) : NULL;
	dm_buf_free(&b);
	return j;
}

static double jnum(const cJSON* j, const char* k) {
	const cJSON* x = cJSON_GetObjectItemCaseSensitive(j, k);
	return cJSON_IsNumber(x) ? x->valuedouble : -1;
}

typedef struct {
	double epoch, rank_corr;
} epoch_rc;

static int cmp_epoch(const void* x, const void* y) {
	double a = ((const epoch_rc*) x)->epoch, b = ((const epoch_rc*) y)->epoch;
	return (a > b) - (a < b);
}

// access and mutation searches; the restart-kernel mode is wanted when the GPU score ranks the
// top programs unlike the restart layout (rank_corr under 0.9) for 3 epochs in a row
static void m7pools(dm_buf* o) {
	static const char* const names[2] = {"access", "mutation"};
	dm_buf_printf(o, "## M7 discovery pools\n\n");
	for (int k = 0; k < 2; k++) {
		char rel[64];
		snprintf(rel, sizeof rel, "keep/discovery/%s/pool.json", names[k]);
		cJSON* pj = root_json(rel);
		if (!pj) {
			dm_buf_printf(o, "- %s: no pool built (`derived pools build`)\n", names[k]);
			continue;
		}
		dm_buf_printf(
			o,
			"- %s: pool of %.0f samples, %.0f train families, %.0f promotion"
			" families\n",
			names[k], jnum(pj, "samples"), jnum(pj, "train_families"),
			jnum(pj, "promotion_families")
		);
		cJSON_Delete(pj);
		snprintf(rel, sizeof rel, "keep/discovery/%s/last.json", names[k]);
		cJSON* lj = root_json(rel);
		if (!lj) {
			dm_buf_printf(o, "  no epoch has finished\n");
			continue;
		}
		const char* why = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(lj, "reason"));
		char wb[300] = "";
		if (why && *why) snprintf(wb, sizeof wb, " (%s)", why);
		dm_buf_printf(
			o,
			"  epoch %.0f: %.0f programs over %.0f s, share %.0f%%, rank_corr %.3f,"
			" promotable %s%s\n",
			jnum(lj, "epoch"), jnum(lj, "evaluated"), jnum(lj, "elapsed_s"), jnum(lj, "share"),
			jnum(lj, "rank_corr"), jnum(lj, "promotable") > 0 ? "yes" : "no", wb
		);
		cJSON_Delete(lj);
		snprintf(rel, sizeof rel, "keep/discovery/%s/candidates.json", names[k]);
		cJSON* cj = root_json(rel);
		if (cj) {
			dm_buf_printf(
				o, "  candidates: %d, promotable %s\n",
				cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(cj, "candidates")),
				cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(cj, "promotable")) ? "yes" : "no"
			);
			cJSON_Delete(cj);
		}
		epoch_rc ep[4096];
		size_t n = 0;
		char dir[PATH_MAX];
		snprintf(rel, sizeof rel, "keep/discovery/%s", names[k]);
		DIR* d = dm_path(dir, sizeof dir, rel) == DM_OK ? opendir(dir) : NULL;
		struct dirent* e;
		while (d && (e = readdir(d)) && n < sizeof ep / sizeof ep[0]) {
			if (strncmp(e->d_name, "epoch-", 6) || !strstr(e->d_name, ".json")) continue;
			char er[128];
			snprintf(er, sizeof er, "%s/%s", rel, e->d_name);
			cJSON* ej = root_json(er);
			if (!ej) continue;
			ep[n].epoch = jnum(ej, "epoch");
			ep[n].rank_corr = jnum(ej, "rank_corr");
			if (ep[n].rank_corr >= 0) n++;
			cJSON_Delete(ej);
		}
		if (d) closedir(d);
		qsort(ep, n, sizeof ep[0], cmp_epoch);
		if (n < 3) {
			dm_buf_printf(
				o, "  restart-kernel mode: undecided (%zu of 3 epochs with rank_corr)\n", n
			);
			continue;
		}
		int low = 1;
		for (size_t i = n - 3; i < n; i++) low &= ep[i].rank_corr < 0.9;
		dm_buf_printf(
			o,
			"  restart-kernel mode: %s (rank_corr of the last 3 epochs %.3f, %.3f,"
			" %.3f; rule: under 0.9 in all 3)\n",
			low ? "needed" : "not needed", ep[n - 3].rank_corr, ep[n - 2].rank_corr,
			ep[n - 1].rank_corr
		);
	}
	dm_buf_printf(o, "\n");
}

static void m12(dm_buf* o) {
	dm_buf_printf(o, "## M12 discovery recall on planted operators (lab only)\n\n");
	char dir[PATH_MAX];
	DIR* d = dm_path(dir, sizeof dir, "keep/lab/runs") == DM_OK ? opendir(dir) : NULL;
	enum
	{
		NOP = 16,
		NT = 512
	};
	struct {
		char name[24], planted[160];
		int runs, rec, mat;
		double t[NT];
		int nt;
	} op[NOP];
	memset(op, 0, sizeof op);
	int nop = 0, runs = 0;
	double programs = 0;
	struct dirent* e;
	while (d && (e = readdir(d))) {
		size_t l = strlen(e->d_name);
		if (l < 6 || strcmp(e->d_name + l - 5, ".json")) continue;
		char p[PATH_MAX + 300];
		snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
		dm_buf b = {0};
		if (dm_read_file(p, &b, 1 << 20, NULL) != DM_OK) continue;
		cJSON* j = b.p ? cJSON_ParseWithLength((const char*) b.p, b.n) : NULL;
		dm_buf_free(&b);
		if (!j) continue;
		runs++;
		programs += cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(j, "evaluated"));
		const cJSON* x;
		cJSON_ArrayForEach(x, cJSON_GetObjectItemCaseSensitive(j, "operators")) {
			const char* nm = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(x, "name"));
			const char* stv = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(x, "status"));
			if (!nm || !stv) continue;
			int k = 0;
			while (k < nop && strcmp(op[k].name, nm)) k++;
			if (k == nop) {
				if (nop == NOP) continue;
				snprintf(op[k].name, sizeof op[k].name, "%s", nm);
				const char* pl =
					cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(x, "planted"));
				snprintf(op[k].planted, sizeof op[k].planted, "%s", pl ? pl : "");
				nop++;
			}
			op[k].runs++;
			op[k].rec += !strcmp(stv, "recovered");
			op[k].mat += strcmp(stv, "missed") != 0;
			const cJSON* ts = cJSON_GetObjectItemCaseSensitive(x, "matched_s");
			if (cJSON_IsNumber(ts) && op[k].nt < NT) op[k].t[op[k].nt++] = ts->valuedouble;
		}
		cJSON_Delete(j);
	}
	if (d) closedir(d);
	if (!runs) {
		dm_buf_printf(
			o, "no data yet: no lab run has finished (one runs every 6 h when `lab` is on).\n\n"
		);
		return;
	}
	int all = 0, mat = 0, rec = 0;
	dm_buf_printf(
		o,
		"%d runs (one seed each), %.0f programs. Recovered = the planted program's predictions on "
		"the"
		" probe samples; matched = validation bytes at most the planted program's.\n",
		runs, programs
	);
	dm_buf_printf(
		o, "operator | planted | runs | recovered | matched | missed | median first match s\n"
	);
	for (int k = 0; k < nop; k++) {
		qsort(op[k].t, (size_t) op[k].nt, sizeof op[k].t[0], cmp_double);
		int n = op[k].nt;
		double med = !n ? -1 : n % 2 ? op[k].t[n / 2] : (op[k].t[n / 2 - 1] + op[k].t[n / 2]) / 2;
		char ms[32];
		snprintf(ms, sizeof ms, med < 0 ? "-" : "%.0f", med);
		dm_buf_printf(
			o, "- %s | %s | %d | %d | %d | %d | %s\n", op[k].name, op[k].planted, op[k].runs,
			op[k].rec, op[k].mat, op[k].runs - op[k].mat, ms
		);
		all += op[k].runs;
		mat += op[k].mat;
		rec += op[k].rec;
	}
	double recall = all ? (double) mat / all : 0;
	dm_buf_printf(
		o,
		"recall (matched or recovered) %.3f, recovered %.3f over %d operator runs; D6 lab gate (>= "
		"0.50)"
		" %s\n\n",
		recall, all ? (double) rec / all : 0, all, recall >= 0.5 ? "met" : "not met"
	);
}

// one row per priced snapshot, ordered so each tier's families arrive contiguous; adapter families
// are workload families, the rest binary families
#define TIER_SQL                                                                                   \
	"SELECT CASE WHEN sn.ladder=5 THEN 0 WHEN b.q>=3 AND sn.ladder IS NOT 4 THEN 1"                \
	" WHEN sn.ladder=4 THEN 3 ELSE 2 END t,"                                                       \
	" CASE WHEN sn.ladder=5 THEN 'w:' || COALESCE(w.wfamily, '') ELSE 'b:' || COALESCE(b.family, " \
	"-b.id) END f,"                                                                                \
	" ss.json" M3_FROM " LEFT JOIN workloads w ON w.run_dyn=sn.run_dyn AND sn.ladder=5"            \
	" WHERE b.domain<>'synthetic' AND b.validation=0 AND sn.validation=0 AND sn.ladder IS NOT "    \
	"6%s ORDER BY t, f"

enum
{
	NTIER = 4
};
static const char* const tier_names[NTIER] = {
	"checked adapter runs (Q4 section)", "corpus runs at Q3 and above", "corpus runs below Q3",
	"instantiate images"
};

typedef struct {
	agg a[NTIER];
	pairs p[NTIER];
	int64_t fams[NTIER];
	int t, open;
	char f[200];
	double num, den;
} tierbox;

static void tier_close(tierbox* x) {
	if (!x->open) return;
	pairs_put(&x->p[x->t], x->num, x->den);
	x->fams[x->t]++;
	x->open = 0;
}

static int tier_cb(void* u, sqlite3_stmt* st) {
	tierbox* x = u;
	int t = sqlite3_column_int(st, 0);
	const char* f = (const char*) sqlite3_column_text(st, 1);
	if (t < 0 || t >= NTIER || !f) return 0;
	if (x->open && (t != x->t || strcmp(f, x->f))) tier_close(x);
	if (!x->open) {
		x->t = t;
		snprintf(x->f, sizeof x->f, "%s", f);
		x->num = x->den = 0;
		x->open = 1;
	}
	agg* a = &x->a[t];
	double o0 = a->oracle, r0 = a->raw;
	add_json(a, (const char*) sqlite3_column_text(st, 2));
	x->num += a->oracle - o0;
	x->den += a->raw - r0;
	return 0;
}

static void mtiers(dm_db* db, int frozen, int draws, dm_buf* o) {
	const char* split = frozen ? FROZEN_FILTER : " AND b.split<>2";
	char sql[1200];
	snprintf(sql, sizeof sql, TIER_SQL, split);
	tierbox* x = calloc(1, sizeof *x);
	if (!x) return;
	dm_db_each(db, sql, "", tier_cb, x);
	tier_close(x);
	dm_buf_printf(o, "## Derived memory by workload tier\n\n");
	dm_buf_printf(
		o, "Oracle and zstd-1 cost as shares of raw bytes (lower means more of the memory is "
		   "derivable); "
		   "bootstrap over families; M5 shares of 0.005 and up; M8 against the parent snapshot.\n\n"
	);
	for (int t = 0; t < NTIER; t++) {
		agg* a = &x->a[t];
		if (!a->snaps || a->raw <= 0) {
			dm_buf_printf(o, "- %s: no priced snapshots\n", tier_names[t]);
			continue;
		}
		double lo, hi, pt;
		bootstrap_ratio(x->p[t].a, x->p[t].b, x->p[t].n, draws, &lo, &hi, &pt);
		dm_buf_printf(
			o, "- %s: %lld families, %lld snapshots, %.1f GiB raw\n", tier_names[t],
			(long long) x->fams[t], (long long) a->snaps, a->raw / 1073741824.0
		);
		dm_buf_printf(
			o, "  oracle %.4f (%.4f to %.4f); zstd-1 %.4f; oracle / zstd-1 %.3f; dead pages %.4f\n",
			pt, lo, hi, a->zstd1 / a->raw, a->zstd1 > 0 ? a->oracle / a->zstd1 : 0,
			a->pages > 0 ? a->dead / a->pages : 0
		);
		double tb = 0, th = 0;
		for (int i = 0; i < DM_NPRED; i++) tb += a->best[i];
		for (int i = 0; i < 13; i++) th += a->hist[i];
		dm_buf_printf(o, "  M5:");
		for (int i = 0; i < DM_NPRED; i++)
			if (tb > 0 && a->best[i] / tb >= 0.005)
				dm_buf_printf(o, " %s %.3f", pred_names[i], a->best[i] / tb);
		if (th > 0)
			dm_buf_printf(
				o, "\n  M8: unchanged %.3f, 2048 or more bytes changed %.3f\n", a->hist[0] / th,
				a->hist[12] / th
			);
		else
			dm_buf_printf(o, "\n  M8: no parent snapshots\n");
	}
	dm_buf_printf(o, "\n");
	for (int t = 0; t < NTIER; t++) {
		free(x->p[t].a);
		free(x->p[t].b);
	}
	free(x);
}

// generated known-answer modules never count toward a real-world figure
#define NOSYN "binary NOT IN (SELECT id FROM binaries WHERE domain='synthetic')"

static void m9(dm_db* db, dm_buf* o) {
	dm_buf_printf(o, "## M9 determinism and ingress\n\n");
	int64_t runs = dm_db_i64(db, 0, "SELECT count(*) FROM runs_dyn WHERE " NOSYN, "");
	if (!runs) {
		dm_buf_printf(o, "no data yet: no dynamic run has been recorded.\n\n");
		return;
	}
	int64_t same =
		dm_db_i64(db, 0, "SELECT count(*) FROM runs_dyn WHERE determinism=1 AND " NOSYN, "");
	int64_t diff =
		dm_db_i64(db, 0, "SELECT count(*) FROM runs_dyn WHERE determinism=0 AND " NOSYN, "");
	int64_t exited =
		dm_db_i64(db, 0, "SELECT count(*) FROM runs_dyn WHERE exited=1 AND " NOSYN, "");
	double ing =
		(double) dm_db_i64(db, 0, "SELECT COALESCE(AVG(ingress),0) FROM runs_dyn WHERE " NOSYN, "");
	dm_buf_printf(
		o,
		"%lld dynamic runs; %lld ran to exit; replay identical %lld, differing %lld, not run %lld; "
		"mean ingress %.0f bytes\n\n",
		(long long) runs, (long long) exited, (long long) same, (long long) diff,
		(long long) (runs - same - diff), ing
	);
	// environment class from the wasi imports a module declares (E = 0 when it has none)
	dm_buf_printf(
		o, "Environment class (executed binaries): E = 0 declares no random_get, clock_time_get or "
		   "poll_oneoff; "
		   "E > 0 declares at least one. A matching replay is consistent with determinism, not "
		   "proof of it.\n"
	);
	for (int cls = 0; cls < 2; cls++) {
		const char* cond = cls ? "env_mask>0" : "env_mask=0";
		char sql[400];
		snprintf(
			sql, sizeof sql, "SELECT count(DISTINCT binary) FROM runs_dyn WHERE %s AND " NOSYN, cond
		);
		int64_t bins = dm_db_i64(db, 0, sql, "");
		snprintf(sql, sizeof sql, "SELECT count(*) FROM runs_dyn WHERE %s AND " NOSYN, cond);
		int64_t n = dm_db_i64(db, 0, sql, "");
		snprintf(
			sql, sizeof sql, "SELECT count(*) FROM runs_dyn WHERE %s AND determinism=1 AND " NOSYN,
			cond
		);
		int64_t m = dm_db_i64(db, 0, sql, "");
		snprintf(
			sql, sizeof sql, "SELECT count(*) FROM runs_dyn WHERE %s AND determinism=0 AND " NOSYN,
			cond
		);
		int64_t d = dm_db_i64(db, 0, sql, "");
		dm_buf_printf(
			o, "- %s: %lld binaries, %lld runs; replay matched %lld, differed %lld, not run %lld\n",
			cls ? "E > 0" : "E = 0", (long long) bins, (long long) n, (long long) m, (long long) d,
			(long long) (n - m - d)
		);
	}
	int64_t unk = dm_db_i64(
		db, 0, "SELECT count(DISTINCT binary) FROM runs_dyn WHERE env_mask<0 AND " NOSYN, ""
	);
	if (unk)
		dm_buf_printf(
			o, "- unknown (recorded before the imports were stored): %lld binaries\n",
			(long long) unk
		);
	dm_buf_printf(
		o, "E > 0 imports (binaries): random_get %lld, clock_time_get %lld, poll_oneoff %lld\n\n",
		(long long) dm_db_i64(
			db, 0, "SELECT count(DISTINCT binary) FROM runs_dyn WHERE (env_mask&1)<>0 AND " NOSYN,
			""
		),
		(long long) dm_db_i64(
			db, 0, "SELECT count(DISTINCT binary) FROM runs_dyn WHERE (env_mask&2)<>0 AND " NOSYN,
			""
		),
		(long long) dm_db_i64(
			db, 0, "SELECT count(DISTINCT binary) FROM runs_dyn WHERE (env_mask&4)<>0 AND " NOSYN,
			""
		)
	);
}

static void others(dm_db* db, dm_buf* o) {
	dm_buf_printf(o, "## Outcomes without data in this report\n\n");
	int64_t cg = dm_db_i64(db, 0, "SELECT count(*) FROM codegen WHERE " NOSYN, "");
	dm_buf_printf(
		o, "- M2 code charge: %lld codegen records%s\n", (long long) cg,
		cg ? " (read the codegen shards)" : "; no data yet"
	);
	int64_t an = dm_db_i64(db, 0, "SELECT count(*) FROM analysis_runs", "");
	dm_buf_printf(
		o,
		"- M3 selector ladders, M5 selector transfer, M6 catalog closure: %lld analysis runs%s\n",
		(long long) an, an ? "" : "; no data yet"
	);
	int64_t de = dm_db_i64(db, 0, "SELECT count(*) FROM discovery WHERE epoch>0", "");
	dm_buf_printf(
		o, "- M7 discovery, M11 Pareto frontier: %lld discovery epochs%s\n\n", (long long) de,
		de ? "" : "; no data yet"
	);
}

// #endregion

// the newest analysis run's JSON, NULL when no analysis has run
static int json_cb(void* u, sqlite3_stmt* st) {
	cJSON** j = u;
	const char* t = (const char*) sqlite3_column_text(st, 0);
	if (t && !*j) *j = cJSON_Parse(t);
	return 0;
}

static const cJSON* regime(const cJSON* m3, const char* name) {
	for (const cJSON* x = m3 ? m3->child : NULL; x; x = x->next) {
		const cJSON* r = cJSON_GetObjectItem(x, "regime");
		if (cJSON_IsString(r) && !strcmp(r->valuestring, name)) return x;
	}
	return NULL;
}

static double ratio(double num, double den) {
	return den > 0 ? num / den : 0;
}

typedef struct {
	int64_t n;
	double raw;
} qsum;

static int qsum_cb(void* u, sqlite3_stmt* st) {
	qsum* x = u;
	x->n = sqlite3_column_int64(st, 0);
	x->raw = sqlite3_column_double(st, 1);
	return 0;
}

// snapshots and raw bytes of one population by Q level; Q levels without snapshots are left out
static void mix_rows(dm_db* db, dm_buf* o, const char* label, const char* where) {
	char sql[900];
	int64_t total = 0;
	double total_raw = 0;
	dm_buf_printf(o, "- %s:", label);
	for (int k = 0; k <= 5; k++) {
		qsum x = {0, 0};
		snprintf(
			sql, sizeof sql,
			"SELECT count(*), COALESCE(SUM(json_extract(ss.json,'$.raw_bytes')),0)"
			" FROM snapshots sn JOIN binaries b ON b.id=sn.binary JOIN snap_stats ss ON "
			"ss.snapshot=sn.id"
			" WHERE %s AND COALESCE(b.q,0)=%d",
			where, k
		);
		dm_db_each(db, sql, "", qsum_cb, &x);
		total += x.n;
		total_raw += x.raw;
		if (x.n)
			dm_buf_printf(
				o, " Q%d %lld snapshots, %.4f GiB raw;", k, (long long) x.n, x.raw / 1073741824.0
			);
	}
	dm_buf_printf(
		o, " total %lld snapshots, %.4f GiB raw\n", (long long) total, total_raw / 1073741824.0
	);
}

// the checkpoint figure beside its baseline, the Q4 headline and the population each headline
// counts
static void mheadline(dm_db* db, dm_buf* o) {
	cJSON* a = NULL;
	dm_db_each(db, "SELECT json FROM analysis_runs ORDER BY id DESC LIMIT 1", "", json_cb, &a);
	dm_buf_printf(o, "## Headline\n\n");
	const cJSON* ck = a ? cJSON_GetObjectItem(a, "checkpoints") : NULL;
	if (ck)
		dm_buf_printf(
			o,
			"- Checkpoints (latest analysis run): page-hash %.1fx (chain median %.1fx), "
			"derived %.1fx (chain median %.1fx) over %.0f snapshots\n",
			jnum(ck, "pagehash_expansion"), jnum(ck, "chain_median_pagehash_expansion"),
			jnum(ck, "derived_expansion"), jnum(ck, "chain_median_derived_expansion"),
			jnum(ck, "snapshots")
		);
	else
		dm_buf_printf(o, "- Checkpoints: no analysis run yet\n");
	const cJSON* h4 = a ? cJSON_GetObjectItem(a, "headline_q4_adapters") : NULL;
	const cJSON* m3 = h4 ? cJSON_GetObjectItem(h4, "m3") : NULL;
	const cJSON *orc = regime(m3, "oracle_std"), *prac = regime(m3, "zstd1_live");
	if (orc && prac)
		dm_buf_printf(
			o,
			"- Q4 adapters (ladder 5, q >= 3): %.0f rows, %.0f binary families, %.0f workload "
			"families; oracle share of raw %.4f (%.4f to %.4f); zstd-1 (live) share of raw %.4f "
			"(%.4f to %.4f)\n",
			jnum(h4, "rows"), jnum(h4, "families"), jnum(h4, "workload_families"),
			jnum(orc, "value"), jnum(orc, "lo"), jnum(orc, "hi"), jnum(prac, "value"),
			jnum(prac, "lo"), jnum(prac, "hi")
		);
	else
		dm_buf_printf(o, "- Q4 adapters: no adapter headline in the latest analysis run\n");
	dm_buf_printf(o, "\nHeadline population by Q level (snapshots and raw GiB):\n");
	mix_rows(
		db, o, "corpus (ladders 0-3, validation 0)",
		"b.validation=0 AND sn.validation=0 AND"
		" b.domain<>'synthetic' AND sn.status='priced' AND b.split IS NOT 2 AND (sn.ladder IS NULL "
		"OR"
		" sn.ladder NOT IN (4, 5, 6))"
	);
	mix_rows(
		db, o, "adapters (ladder 5, validation 0)",
		"b.validation=0 AND sn.validation=0 AND"
		" b.domain<>'synthetic' AND sn.status='priced' AND sn.ladder=5"
	);
	dm_buf_printf(o, "\n");
	cJSON_Delete(a);
}

// training captures (ladder 6): the Drupal family only; WordPress and other sites stay out of every
// line
#define CAP_SITES 3
#define CAP_DIRS 64
static const char* const CAP_SITE[CAP_SITES] = {"drupal", "thunder", "varbase"};

typedef struct {
	int64_t snaps[CAP_SITES];
	double raw[CAP_SITES], orc[CAP_SITES], z1[CAP_SITES];
	char dir[CAP_DIRS][96];
	int dir_site[CAP_DIRS], ndir;
	uint32_t fam[CAP_DIRS];
	int nfam;
} capbox;

// the site and the class directory come from keep/import/snapshots/p4cap-<site>-<class>/<route>.mem
static int cap_cb(void* u, sqlite3_stmt* st) {
	capbox* x = u;
	const char* path = (const char*) sqlite3_column_text(st, 0);
	const char* js = (const char*) sqlite3_column_text(st, 2);
	if (!path || !js) return 0;
	const char* file = strrchr(path, '/');
	if (!file || file == path) return 0;
	const char* d0 = file - 1;
	while (d0 > path && *(d0 - 1) != '/') d0--;
	size_t dl = (size_t) (file - d0);
	if (dl >= sizeof x->dir[0] || strncmp(d0, "p4cap-", 6)) return 0;
	char dir[96];
	memcpy(dir, d0, dl);
	dir[dl] = 0;
	const char *site = dir + 6, *dash = strchr(site, '-');
	size_t sl = dash ? (size_t) (dash - site) : strlen(site);
	int s = -1;
	for (int k = 0; k < CAP_SITES; k++)
		if (strlen(CAP_SITE[k]) == sl && !strncmp(CAP_SITE[k], site, sl)) s = k;
	if (s < 0) return 0;
	cJSON* j = cJSON_Parse(js);
	if (!j) return 0;
	x->snaps[s]++;
	x->raw[s] += jnum(j, "raw_bytes");
	x->orc[s] += jnum(j, "cost_oracle");
	x->z1[s] += jnum(j, "cost_zstd1");
	cJSON_Delete(j);
	uint32_t fam = (uint32_t) sqlite3_column_int64(st, 1);
	int seen = 0;
	for (int i = 0; i < x->nfam; i++) seen |= x->fam[i] == fam;
	if (!seen && x->nfam < CAP_DIRS) x->fam[x->nfam++] = fam;
	seen = 0;
	for (int i = 0; i < x->ndir; i++) seen |= !strcmp(x->dir[i], dir);
	if (!seen && x->ndir < CAP_DIRS) {
		snprintf(x->dir[x->ndir], sizeof x->dir[0], "%s", dir);
		x->dir_site[x->ndir++] = s;
	}
	return 0;
}

static void mcaptures(dm_db* db, dm_buf* o) {
	dm_buf_printf(o, "## Training captures (ladder 6)\n\n");
	capbox* x = calloc(1, sizeof *x);
	if (!x) {
		dm_buf_printf(o, "out of memory\n\n");
		return;
	}
	dm_db_each(
		db,
		"SELECT sn.path, b.family, ss.json FROM snapshots sn JOIN binaries b ON b.id=sn.binary"
		" JOIN snap_stats ss ON ss.snapshot=sn.id WHERE sn.ladder=6 AND sn.status='priced'",
		"", cap_cb, x
	);
	int64_t n = 0;
	double raw = 0, orc = 0, z1 = 0;
	int sites = 0;
	for (int s = 0; s < CAP_SITES; s++) {
		n += x->snaps[s];
		raw += x->raw[s];
		orc += x->orc[s];
		z1 += x->z1[s];
		sites += x->snaps[s] > 0;
	}
	dm_buf_printf(
		o,
		"Captures are in no corpus, adapter or validation figure. This section covers the Drupal "
		"family (drupal, thunder, varbase); other sites are left out of every line.\n\n"
	);
	dm_buf_printf(
		o,
		"- binary families %d, deployment families %d, workload families %d (class directories)\n",
		x->nfam, sites, x->ndir
	);
	dm_buf_printf(
		o,
		"- snapshots %lld, raw %.0f B, oracle ratio %.4f, zstd-1 per page ratio %.4f "
		"(raw bytes over cost)\n",
		(long long) n, raw, ratio(raw, orc), ratio(raw, z1)
	);
	for (int s = 0; s < CAP_SITES; s++) {
		int d = 0;
		for (int i = 0; i < x->ndir; i++) d += x->dir_site[i] == s;
		dm_buf_printf(
			o,
			"- %s: %lld snapshots, %d workload families, oracle ratio %.4f, zstd-1 per page ratio "
			"%.4f\n",
			CAP_SITE[s], (long long) x->snaps[s], d, ratio(x->raw[s], x->orc[s]),
			ratio(x->raw[s], x->z1[s])
		);
	}
	int64_t bfam = dm_db_i64(db, 0, "SELECT count(DISTINCT family) FROM binaries WHERE q=5", "");
	dm_buf_printf(
		o,
		"- production fixtures: binary families %lld (q 5), workload families %d (captures' class "
		"directories), counted apart\n",
		(long long) bfam, x->ndir
	);
	dm_buf_printf(o, "\n");
	free(x);
}

int dm_report_build(dm_db* db, int full, int frozen, dm_buf* out) {
	int draws = full ? 1000 : 200;
	dm_buf_printf(out, "# Derived-memory interim report\n\n");
	dm_buf_printf(
		out,
		"INTERIM: built from what exists at this moment; later data can move every number. "
		"%s\n\n",
		frozen ? "FROZEN TEST SPLIT INCLUDED." : "The test split is left out."
	);
	mheadline(db, out);
	mcaptures(db, out);
	m10(db, out);
	mdiversity(db, out);
	mq(db, out);
	madapt(db, out);
	m1(db, frozen, draws, out);
	m3(db, frozen, draws, out);
	m4(db, frozen, out);
	mtiers(db, frozen, draws, out);
	m9(db, out);
	m12(out);
	m7pools(out);
	others(db, out);
	return DM_OK;
}
