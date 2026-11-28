#include "../../vendor/cjson/cJSON.h"
#include "ctl.h"
#include "dsl.h"
#include "log.h"
#include "safeio.h"
#include "shard.h"
#include "stage.h"
#include "util.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define ANALYSIS_CAP (4u << 20)

// #region uptime

static void uptime_key(char* k, size_t n, int run) {
	snprintf(k, n, "uptime:%d", run);
}

int64_t dm_uptime_get(dm_db* db, int run) {
	char k[32], v[48];
	uptime_key(k, sizeof k, run);
	if (dm_ctl_get(db, k, v, sizeof v)) return 0;
	return (int64_t) strtod(v, NULL);
}

int64_t dm_uptime_advance(dm_db* db, int run, double dt) {
	char k[32], v[48] = "0";
	uptime_key(k, sizeof k, run);
	dm_ctl_get(db, k, v, sizeof v);
	double t = strtod(v, NULL) + (dt > 0 ? dt : 0);
	snprintf(v, sizeof v, "%.1f", t);
	dm_ctl_put(db, k, v);
	return (int64_t) t;
}

// #endregion

// #region pieces

static int text_cb(void* u, sqlite3_stmt* st) {
	char** out = u;
	const char* t = (const char*) sqlite3_column_text(st, 0);
	*out = t ? strdup(t) : NULL;
	return 1;
}

static char* latest_text(dm_db* db, const char* sql) {
	char* out = NULL;
	dm_db_each(db, sql, "", text_cb, &out);
	return out;
}

static int copy_file(const char* from, const char* to, dm_error* err) {
	dm_buf b = {0};
	int rc = dm_read_file(from, &b, 256u << 20, err);
	if (rc == DM_OK) rc = dm_write_file(to, b.p ? b.p : (const uint8_t*) "", b.n, err);
	dm_buf_free(&b);
	return rc;
}

static int exists_file(const char* p) {
	return access(p, F_OK) == 0;
}

// the frozen catalog's totals; gain_val sums overlap when two programs win the same page, so the
// sum is an upper bound on what the catalog saves together and the best single program is a lower
// one
static void catalog_totals(const char* path, int* n, int64_t* sum, int64_t* best, int64_t* epoch) {
	*n = 0;
	*sum = *best = *epoch = 0;
	dm_buf b = {0};
	if (dm_read_file(path, &b, 64u << 20, NULL) != DM_OK) return;
	cJSON* j = cJSON_Parse((const char*) b.p);
	dm_buf_free(&b);
	if (!j) return;
	cJSON* ep = cJSON_GetObjectItemCaseSensitive(j, "epoch");
	if (cJSON_IsNumber(ep)) *epoch = (int64_t) ep->valuedouble;
	cJSON *pr = cJSON_GetObjectItemCaseSensitive(j, "programs"), *p;
	cJSON_ArrayForEach(p, pr) {
		cJSON* g = cJSON_GetObjectItemCaseSensitive(p, "gain_val");
		if (!cJSON_IsNumber(g)) continue;
		(*n)++;
		*sum += (int64_t) g->valuedouble;
		if ((int64_t) g->valuedouble > *best) *best = (int64_t) g->valuedouble;
	}
	cJSON_Delete(j);
}

typedef struct {
	double elapsed_s, val_saved;
	int64_t hours;
	int found;
} prevck;

static int prev_cb(void* u, sqlite3_stmt* st) {
	prevck* p = u;
	p->found = 1;
	p->hours = sqlite3_column_int64(st, 0);
	p->elapsed_s = sqlite3_column_double(st, 1);
	p->val_saved = (double) sqlite3_column_int64(st, 2);
	return 1;
}

static void add_json_text(cJSON* o, const char* key, const char* text) {
	cJSON* v = text ? cJSON_Parse(text) : NULL;
	if (v)
		cJSON_AddItemToObject(o, key, v);
	else
		cJSON_AddNullToObject(o, key);
}

// #endregion

// #region write

typedef struct {
	const char* name; // file name in the frozen directory and in R2
	const char* src;  // path under ROOT
} frozen_src;

int dm_checkpoint_write(dm_db* db, int run, int hours, int64_t uptime_s, dm_error* err) {
	if (hours < 0 || hours > 100000)
		return dm_err_set(err, DM_EINVAL, "checkpoint hours out of range");
	if (dm_db_i64(
			db, 0, "SELECT count(*) FROM checkpoints WHERE run=? AND hours=?", "ii", run, hours
		))
		return dm_err_set(err, DM_EREFUSE, "run %d already has the %dh checkpoint", run, hours);

	// report: the test split stays out, as in every interim report
	dm_buf rep = {0};
	dm_report_build(db, 1, 0, &rep);
	char* analysis = NULL;
	char* an_at =
		latest_text(db, "SELECT CAST(at AS TEXT) FROM analysis_runs ORDER BY id DESC LIMIT 1");
	if (an_at) {
		analysis = latest_text(db, "SELECT json FROM analysis_runs ORDER BY id DESC LIMIT 1");
		if (analysis && strlen(analysis) > ANALYSIS_CAP) {
			free(analysis);
			analysis = NULL;
		}
	}
	char* disc =
		latest_text(db, "SELECT json FROM discovery WHERE epoch>0 ORDER BY epoch DESC LIMIT 1");

	// freeze the current catalog candidate and selector
	char dir[PATH_MAX], rel[96], path[PATH_MAX], src[PATH_MAX];
	snprintf(rel, sizeof rel, "keep/catalog/%dh", hours);
	if (dm_path(dir, sizeof dir, rel) || dm_mkdir_p(dir, err)) {
		dm_buf_free(&rep);
		free(analysis);
		free(an_at);
		free(disc);
		return err && err->code ? err->code : DM_EIO;
	}
	frozen_src fs[4] = {
		{"catalog.json", "keep/catalog.json"},
		{"selector.c", "reports/selector.c"},
		{"selector.ts", "reports/selector.ts"},
		{"selector.tree", "reports/selector.tree"}
	};
	const char* kept[4];
	int nkept = 0;
	for (int i = 0; i < 4; i++) {
		// the selector files are the real analysis's only once a real analysis ran
		if (i > 0 && !an_at) continue;
		if (dm_path(src, sizeof src, fs[i].src) || !exists_file(src)) continue;
		snprintf(path, sizeof path, "%s/%s", dir, fs[i].name);
		if (copy_file(src, path, NULL) == DM_OK) kept[nkept++] = fs[i].name;
	}
	snprintf(path, sizeof path, "%s/catalog.json", dir);
	int ncat;
	int64_t vsum, vbest, cepoch;
	catalog_totals(path, &ncat, &vsum, &vbest, &cepoch);

	// release-validation families are read only here, never by the discovery tick
	dm_error re = {0};
	int rrc = dm_discovery_release_check(dm_root(), 0, &re);

	// validation bytes saved per GPU-hour since the previous checkpoint of the run
	double elapsed = 0;
	int gpu = 0;
	cJSON* dj = disc ? cJSON_Parse(disc) : NULL;
	if (dj) {
		cJSON *e = cJSON_GetObjectItemCaseSensitive(dj, "elapsed_s"),
			  *g = cJSON_GetObjectItemCaseSensitive(dj, "gpu");
		if (cJSON_IsNumber(e)) elapsed = e->valuedouble;
		if (cJSON_IsNumber(g)) gpu = g->valueint != 0;
		cJSON_Delete(dj);
	}
	prevck pv = {0};
	dm_db_each(
		db,
		"SELECT hours, COALESCE(elapsed_s,0), COALESCE(val_saved,0) FROM checkpoints WHERE run=? "
		"AND"
		" hours<? ORDER BY hours DESC LIMIT 1",
		"ii", prev_cb, &pv, run, hours
	);
	double gpu_s = gpu && elapsed > pv.elapsed_s ? elapsed - pv.elapsed_s : 0;
	double gpu_h = gpu_s / 3600.0;
	int64_t dv = vsum - (int64_t) pv.val_saved;

	cJSON* o = cJSON_CreateObject();
	cJSON_AddNumberToObject(o, "schema", DM_SCHEMA);
	cJSON_AddNumberToObject(o, "run", run);
	cJSON_AddNumberToObject(o, "hours", hours);
	cJSON_AddNumberToObject(o, "uptime_s", (double) uptime_s);
	cJSON_AddNumberToObject(o, "at", (double) dm_now());
	cJSON_AddStringToObject(o, "report", rep.p ? (const char*) rep.p : "");
	add_json_text(o, "analysis", analysis);
	if (an_at) cJSON_AddNumberToObject(o, "analysis_at", atof(an_at));
	add_json_text(o, "discovery", disc);
	// the access and mutation searches keep their epochs in files, not in the discovery table
	cJSON* pools = cJSON_AddObjectToObject(o, "discovery_pools");
	static const char* const pool_names[2] = {"access", "mutation"};
	for (int i = 0; i < 2; i++) {
		char lrel[64], lp[PATH_MAX];
		snprintf(lrel, sizeof lrel, "keep/discovery/%s/last.json", pool_names[i]);
		dm_buf lb = {0};
		if (dm_path(lp, sizeof lp, lrel) == DM_OK && exists_file(lp))
			dm_read_file(lp, &lb, 16u << 20, NULL);
		if (lb.n) dm_buf_put(&lb, "", 1);
		add_json_text(pools, pool_names[i], lb.n ? (const char*) lb.p : NULL);
		dm_buf_free(&lb);
	}
	cJSON* c = cJSON_AddObjectToObject(o, "catalog");
	cJSON_AddNumberToObject(c, "programs", ncat);
	cJSON_AddNumberToObject(c, "epoch", (double) cepoch);
	cJSON_AddNumberToObject(c, "validation_saved_sum", (double) vsum);
	cJSON_AddNumberToObject(c, "validation_saved_best", (double) vbest);
	cJSON_AddStringToObject(
		c, "note",
		"sum of gain_val over the catalog programs: an upper bound, as programs can win the same "
		"page"
	);
	cJSON* r = cJSON_AddObjectToObject(o, "validation_per_gpu_hour");
	cJSON_AddNumberToObject(r, "previous_checkpoint_hours", pv.found ? (double) pv.hours : 0);
	cJSON_AddNumberToObject(r, "gpu_hours", gpu_h);
	cJSON_AddNumberToObject(r, "validation_saved_delta", (double) dv);
	if (gpu_h > 0)
		cJSON_AddNumberToObject(r, "rate", (double) dv / gpu_h);
	else
		cJSON_AddNullToObject(r, "rate");
	cJSON_AddStringToObject(
		r, "basis",
		gpu_h > 0 ? "catalog gain_val sum delta over the residual search seconds the discovery "
					"table's elapsed_s advanced"
				  : "not measured: the discovery table shows no residual search time since the "
					"previous checkpoint"
	);
	cJSON* rel_o = cJSON_AddObjectToObject(o, "release_check");
	cJSON_AddBoolToObject(rel_o, "ok", rrc == DM_OK);
	cJSON_AddStringToObject(
		rel_o, "note",
		rrc == DM_OK ? "keep/discovery/release-NNNN.json when a catalog and release samples exist"
					 : re.msg
	);
	cJSON* fz = cJSON_AddObjectToObject(o, "frozen");
	cJSON_AddStringToObject(fz, "dir", rel);
	cJSON* fl = cJSON_AddArrayToObject(fz, "files");
	for (int i = 0; i < nkept; i++) cJSON_AddItemToArray(fl, cJSON_CreateString(kept[i]));
	char* txt = cJSON_Print(o);
	cJSON_Delete(o);
	dm_buf_free(&rep);
	free(analysis);
	free(an_at);
	free(disc);
	if (!txt) return dm_err_set(err, DM_ENOMEM, "out of memory");

	char rp[PATH_MAX];
	snprintf(rel, sizeof rel, "reports/checkpoint-%dh.json", hours);
	int rc = dm_path(rp, sizeof rp, rel);
	if (rc == DM_OK) rc = dm_write_file(rp, txt, strlen(txt), err);
	size_t tn = strlen(txt);
	free(txt);
	if (rc) return rc;
	dm_db_run(
		db,
		"INSERT INTO checkpoints(run, hours, at, uptime_s, elapsed_s, val_saved, path) "
		"VALUES(?,?,?,?,?,?,?)",
		"iilldls", run, hours, dm_now(), uptime_s, elapsed, vsum, rp
	);

	// both go to R2 under runs/<run>/checkpoints/<h>h/ through the usual upload stage
	for (int i = -1; i < nkept; i++) {
		const char* name = i < 0 ? "checkpoint.json" : kept[i];
		char from[PATH_MAX], to[PATH_MAX], key[256];
		if (i < 0)
			snprintf(from, sizeof from, "%s", rp);
		else
			snprintf(from, sizeof from, "%s/%s", dir, name);
		snprintf(to, sizeof to, "%s/out/ck-%d-%dh-%s", dm_spool_root(), run, hours, name);
		snprintf(key, sizeof key, "derived/v1/runs/%d/checkpoints/%dh/%s", run, hours, name);
		dm_error e = {0};
		if (copy_file(from, to, &e) == DM_OK &&
			dm_shard_add_file(db, "checkpoint", run, to, key, &e) == DM_OK)
			continue;
		dm_log(DM_LOG_WARN, "checkpoint %dh: %s not queued for upload: %s", hours, name, e.msg);
	}
	dm_db_event(
		db, "info", "checkpoint %dh written (uptime %llds): %d programs frozen, %zu report bytes",
		hours, (long long) uptime_s, ncat, tn
	);
	dm_log(DM_LOG_INFO, "checkpoint %dh written to %s", hours, rp);
	return DM_OK;
}

int dm_checkpoint_tick(dm_db* db, int run, int64_t uptime_s) {
	static const int due[] = DM_CHECKPOINT_HOURS;
	int n = 0;
	for (size_t i = 0; i < sizeof due / sizeof due[0]; i++) {
		if (uptime_s < (int64_t) due[i] * 3600) break;
		if (dm_db_i64(
				db, 0, "SELECT count(*) FROM checkpoints WHERE run=? AND hours=?", "ii", run, due[i]
			))
			continue;
		dm_error e = {0};
		if (dm_checkpoint_write(db, run, due[i], uptime_s, &e) == DM_OK)
			n++;
		else
			dm_log(DM_LOG_WARN, "checkpoint %dh failed: %s", due[i], e.msg);
	}
	return n;
}

// #endregion
