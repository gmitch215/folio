#include "dynq.h"
#include "stage.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

// #region cut-offs

void dm_qcfg_load(dm_db* db, dm_qcfg* c) {
	char b[64];
	c->q2_fuel = 1ull << 24;
	c->q3_fuel = 1ull << 26;
	c->q2_pages = 16;
	c->q3_pages = 256;
	if (dm_set_get(db, "q2_fuel", b, sizeof b) == 0 && strtoull(b, NULL, 10))
		c->q2_fuel = strtoull(b, NULL, 10);
	if (dm_set_get(db, "q3_fuel", b, sizeof b) == 0 && strtoull(b, NULL, 10))
		c->q3_fuel = strtoull(b, NULL, 10);
	if (dm_set_get(db, "q2_pages", b, sizeof b) == 0) c->q2_pages = (uint32_t) strtoul(b, NULL, 10);
	if (dm_set_get(db, "q3_pages", b, sizeof b) == 0) c->q3_pages = (uint32_t) strtoul(b, NULL, 10);
}

// #endregion

// #region pages changed

int64_t dm_q_pages_changed(const char* module_path, const char* snap_path) {
	dm_buf bytes = {0};
	dm_error e = {0};
	if (dm_read_file(module_path, &bytes, 1u << 30, &e) != DM_OK) return -1;
	dm_static* st = NULL;
	dm_mem img = {0}, snap = {0};
	int64_t out = -1;
	if (dm_static_analyze(bytes.p, bytes.n, &st, &e) == DM_OK &&
		dm_static_init_image(bytes.p, bytes.n, st, &img, &e) == DM_OK) {
		if (dm_snapshot_load(snap_path, &snap, &e) == DM_OK) {
			out = dm_dyn_pages_changed(&snap, &img);
			dm_mem_free(&snap);
		}
		dm_mem_free(&img);
	}
	if (st) dm_static_free(st);
	dm_buf_free(&bytes);
	return out;
}

// #endregion

// the dyn result's JSON with the observed fields, the pages changed and the level spliced in
int dm_q_result_json(
	const dm_dyn_result* r, const dm_dyn_obs* o, int64_t pages_changed, int q, dm_buf* out
) {
	int rc = dm_dyn_result_to_json(r, out);
	if (rc || !out->n || out->p[out->n - 1] != '}') return rc ? rc : DM_EINVAL;
	out->n--;
	rc = dm_buf_printf(out, ",");
	if (!rc) rc = dm_dyn_obs_json(o, out);
	if (!rc)
		rc = dm_buf_printf(out, ",\"pages_changed\":%lld,\"q\":%d}", (long long) pages_changed, q);
	return rc;
}

// #region levels in the db

// per binary: an imported snapshot chain is Q5, else the highest Q of its runs, else Q1 when it has
// an instantiate image, else Q0 (static only). Adapter runs are left out: their Q4 lives on the run
// and its ladder-5 snapshots, so a binary's level stays the historical Q0-Q3 one
#define BINARY_Q                                                                                   \
	"CASE WHEN EXISTS (SELECT 1 FROM snapshots s WHERE s.binary=binaries.id AND s.ladder=3) THEN " \
	"5"                                                                                            \
	" WHEN EXISTS (SELECT 1 FROM runs_dyn r WHERE r.binary=binaries.id AND r.input NOT LIKE "      \
	"'adapt:%')"                                                                                   \
	" THEN (SELECT max(r.q) FROM runs_dyn r WHERE r.binary=binaries.id AND r.input NOT LIKE "      \
	"'adapt:%')"                                                                                   \
	" WHEN EXISTS (SELECT 1 FROM snapshots s WHERE s.binary=binaries.id AND s.ladder=4) THEN 1 "   \
	"ELSE 0 END"

int dm_q_update_binary(dm_db* db, int64_t bin) {
	return dm_db_run(db, "UPDATE binaries SET q=" BINARY_Q " WHERE id=?", "l", bin);
}

typedef struct {
	int64_t id, fuel_lo, pages;
	int nsnaps;
} runrow;

typedef struct {
	runrow* v;
	size_t n, cap;
} runlist;

static int run_cb(void* u, sqlite3_stmt* st) {
	runlist* l = u;
	if (l->n == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 1024;
		runrow* q = realloc(l->v, l->cap * sizeof *q);
		if (!q) return 1;
		l->v = q;
	}
	runrow* r = &l->v[l->n++];
	r->id = sqlite3_column_int64(st, 0);
	r->nsnaps = sqlite3_column_int(st, 1);
	r->fuel_lo = sqlite3_column_int64(st, 2);
	r->pages = sqlite3_column_type(st, 3) == SQLITE_NULL ? -1 : sqlite3_column_int64(st, 3);
	return 0;
}

int dm_q_requalify(dm_db* db, int64_t* runs, int64_t* bins, dm_error* err) {
	dm_qcfg qc;
	dm_qcfg_load(db, &qc);
	runlist l = {0};
	// adapter runs are levelled by their correctness check, not the fuel rule
	dm_db_each(
		db,
		"SELECT id, COALESCE(nsnaps,0), COALESCE(fuel_lo,0), pages_changed FROM runs_dyn"
		" WHERE COALESCE(input,'') NOT LIKE 'adapt:%'",
		"", run_cb, &l
	);
	int rc = dm_db_begin(db);
	if (rc) {
		free(l.v);
		return dm_err_set(err, DM_EIO, "requalify: cannot begin a transaction");
	}
	for (size_t i = 0; i < l.n; i++)
		dm_db_run(
			db, "UPDATE runs_dyn SET q=? WHERE id=?", "il",
			dm_q_level(&qc, l.v[i].nsnaps, (uint64_t) l.v[i].fuel_lo, l.v[i].pages), l.v[i].id
		);
	dm_db_run(db, "UPDATE binaries SET q=" BINARY_Q, "");
	if (bins) *bins = dm_db_changes(db);
	dm_db_commit(db);
	if (runs) *runs = (int64_t) l.n;
	dm_db_event(
		db, "info", "requalified %zu runs (q2_fuel %llu, q3_fuel %llu, q2_pages %u, q3_pages %u)",
		l.n, (unsigned long long) qc.q2_fuel, (unsigned long long) qc.q3_fuel, qc.q2_pages,
		qc.q3_pages
	);
	free(l.v);
	return DM_OK;
}

// #endregion
