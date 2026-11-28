#include "../../src/control/ctl.h"
#include "../../src/core/db.h"
#include "../../src/core/log.h"
#include "../../src/pipeline/adapt.h"
#include "../../src/pipeline/stage.h"
#include "../../src/scheduling/scheduler.h"
#include "core_test.h"

#include <fcntl.h>

static char root[600], spool[700];

// a module with one memory of one page and nothing else
static const uint8_t MOD[] = {0, 'a', 's', 'm', 1, 0, 0, 0, 5, 3, 1, 0, 1};

static dm_db* open_fresh(const char* name) {
	char p[800];
	dm_error e;
	dm_db* db = NULL;
	snprintf(p, sizeof p, "%s/state/%s.db", root, name);
	if (dm_db_open(p, &db, &e)) {
		fprintf(stderr, "open: %s\n", e.msg);
		exit(2);
	}
	return db;
}

static void put(const char* path, const void* p, size_t n) {
	dm_error e;
	char d[800];
	snprintf(d, sizeof d, "%s", path);
	char* s = strrchr(d, '/');
	*s = 0;
	if (dm_mkdir_p(d, &e) || dm_write_file(path, p, n, &e)) {
		fprintf(stderr, "put %s: %s\n", path, e.msg);
		exit(2);
	}
}

static void puts_at(const char* dir, const char* rel, const char* text) {
	char p[900];
	snprintf(p, sizeof p, "%s/%s", dir, rel);
	put(p, text, strlen(text));
}

// a memory image of npages pages; the first `dirty` pages hold `fill`
static void image(const char* path, int npages, int dirty, uint8_t fill) {
	size_t n = (size_t) npages * 65536;
	uint8_t* b = calloc(1, n);
	for (int p = 0; p < dirty; p++) memset(b + (size_t) p * 65536, fill, 4096);
	put(path, b, n);
	free(b);
}

// a v1 manifest; corr is inserted into the correctness object after ok and check
static void manifest(
	const char* dir, const char* adapter, const char* size, const char* sha, int ok,
	const char* extra_boundary, const char* corr, const char* tail
) {
	char p[800], js[4096];
	snprintf(p, sizeof p, "%s/manifest.json", dir);
	snprintf(
		js, sizeof js,
		"{\"version\":1,\"adapter\":\"%s\",\"size\":\"%s\",\"family\":\"fam-%s\",\"domain\":"
		"\"images\","
		"\"provenance\":\"source-built\",\"host\":{\"name\":\"node\",\"version\":\"v26\"},\"module_"
		"sha256\":\"%s\","
		"\"boundaries\":[{\"seq\":0,\"name\":\"init\",\"file\":\"mem/"
		"0000-init.mem\",\"t_ms\":1,\"ops\":0}%s],"
		"\"correctness\":{\"ok\":%s,\"check\":\"golden\"%s},\"metrics\":{\"ops\":5}%s}",
		adapter, size, adapter, sha, extra_boundary, ok ? "true" : "false", corr, tail
	);
	put(p, js, strlen(js));
}

static void mod_sha(char out[65]) {
	dm_sha256_hex(MOD, sizeof MOD, out);
}

static void test_q(void) {
	int sem;
	CHECK(dm_adapt_q(1, 1, 16, 16, &sem) == 4 && sem == 1);
	CHECK(dm_adapt_q(1, 1, 15, 16, &sem) == 2 && sem == 1);
	// a self-reported pass never reaches Q4
	CHECK(dm_adapt_q(1, 0, 400, 16, &sem) == 2 && sem == 2);
	CHECK(dm_adapt_q(0, 0, 400, 16, &sem) == 2 && sem == 0);
	CHECK(dm_adapt_q(0, 0, 3, 16, &sem) == 1 && sem == 0);
	CHECK(dm_adapt_q(1, 0, 3, 16, &sem) == 2 && sem == 2);
}

static int loads(const char* dir) {
	dm_adapt_manifest* m = dm_adapt_manifest_new();
	dm_error e;
	int rc = dm_adapt_manifest_load(dir, m, &e);
	dm_adapt_manifest_free(m);
	free(m);
	return rc;
}

static void test_manifest_rules(void) {
	char sha[65], d[800], p[900];
	mod_sha(sha);
	snprintf(d, sizeof d, "%s/adapt/9/rules", spool);
	snprintf(p, sizeof p, "%s/mem/0000-init.mem", d);
	image(p, 1, 1, 7);
	snprintf(p, sizeof p, "%s/mem/0001-done.mem", d);
	image(p, 1, 1, 9);
	const char* two =
		",{\"seq\":1,\"name\":\"done\",\"file\":\"mem/0001-done.mem\",\"t_ms\":5,\"ops\":5}";
	manifest(d, "rules", "s", sha, 1, two, "", "");
	dm_adapt_manifest* m = dm_adapt_manifest_new();
	dm_error e;
	CHECK(
		dm_adapt_manifest_load(d, m, &e) == DM_OK && m->nb == 2 && m->ok && m->nmod == 1 &&
		m->nmem == 1 && !strcmp(m->family, "fam-rules") &&
		strstr(m->b[1].path[0], "0001-done.mem") && m->json && strstr(m->json, "golden") &&
		m->compare == DM_CMP_SELF
	);
	dm_adapt_manifest_free(m);
	free(m);
	manifest(
		d, "rules", "s", sha, 1, ",{\"seq\":0,\"name\":\"again\",\"file\":\"mem/0001-done.mem\"}",
		"", ""
	);
	CHECK(loads(d) == DM_EINVAL);
	manifest(
		d, "rules", "s", sha, 1,
		",{\"seq\":1,\"name\":\"up\",\"file\":\"../rules/mem/0001-done.mem\"}", "", ""
	);
	CHECK(loads(d) == DM_EINVAL);
	manifest(
		d, "rules", "s", sha, 1, ",{\"seq\":1,\"name\":\"abs\",\"file\":\"/etc/passwd\"}", "", ""
	);
	CHECK(loads(d) == DM_EINVAL);
	snprintf(p, sizeof p, "%s/mem/link.mem", d);
	CHECK(symlink("0001-done.mem", p) == 0);
	manifest(
		d, "rules", "s", sha, 1, ",{\"seq\":1,\"name\":\"ln\",\"file\":\"mem/link.mem\"}", "", ""
	);
	CHECK(loads(d) == DM_EINVAL);
	manifest(d, "rules", "x", sha, 1, two, "", "");
	CHECK(loads(d) == DM_EINVAL);
	manifest(d, "rules", "s", "ABC", 1, two, "", "");
	CHECK(loads(d) == DM_EINVAL);
	manifest(
		d, "rules", "s", sha, 1, two, "",
		",\"profile\":{\"file\":\"mem/0001-done.mem\",\"boundary\":7}"
	);
	CHECK(loads(d) == DM_EINVAL);
	// a sha256 check needs both the output and the golden path; the golden path stays relative
	manifest(
		d, "rules", "s", sha, 1, two, ",\"compare\":\"sha256\",\"output\":\"mem/0001-done.mem\"", ""
	);
	CHECK(loads(d) == DM_EINVAL);
	manifest(
		d, "rules", "s", sha, 1, two,
		",\"compare\":\"sha256\",\"output\":\"mem/0001-done.mem\",\"golden\":\"../x\"", ""
	);
	CHECK(loads(d) == DM_EINVAL);
	manifest(d, "rules", "s", sha, 1, two, ",\"compare\":\"bogus\"", "");
	CHECK(loads(d) == DM_EINVAL);
	// a module.wasm that does not match the declared sha256
	snprintf(p, sizeof p, "%s/module.wasm", d);
	put(p, MOD, sizeof MOD - 1);
	manifest(d, "rules", "s", sha, 1, two, "", "");
	CHECK(loads(d) == DM_EINVAL);
}

static void test_ingest(void) {
	dm_db* db = open_fresh("ingest");
	char sha[65], d[800], p[900];
	mod_sha(sha);
	snprintf(d, sizeof d, "%s/adapt/1/w1", spool);
	snprintf(p, sizeof p, "%s/mem/0000-init.mem", d);
	image(p, 32, 1, 1);
	snprintf(p, sizeof p, "%s/mem/0001-load.mem", d);
	image(p, 32, 24, 2);
	snprintf(p, sizeof p, "%s/mem/0002-done.mem", d);
	image(p, 32, 20, 3);
	snprintf(p, sizeof p, "%s/module.wasm", d);
	put(p, MOD, sizeof MOD);
	// the output and its pinned golden digest in the adapter directory
	puts_at(d, "out/result.txt", "42 rows\n");
	char gsha[65], adir[800];
	dm_sha256_hex("42 rows\n", 8, gsha);
	snprintf(adir, sizeof adir, "%s/adapters/imgtool", root);
	puts_at(adir, "golden/s.sha256", gsha);
	const char* corr =
		",\"compare\":\"sha256\",\"output\":\"out/result.txt\",\"golden\":\"golden/s.sha256\"";
	const char* bounds =
		",{\"seq\":1,\"name\":\"load\",\"file\":\"mem/0001-load.mem\",\"t_ms\":3},"
		"{\"seq\":2,\"name\":\"done\",\"file\":\"mem/0002-done.mem\",\"t_ms\":900,\"ops\":5}";
	manifest(d, "imgtool", "s", sha, 1, bounds, corr, "");
	dm_adapt_result r;
	dm_error e;
	CHECK(dm_adapt_ingest(db, d, 1, 0, &r, &e) == DM_OK);
	CHECK(
		r.q == 4 && r.sem == 1 && r.verified == 1 && r.nsnaps == 3 && r.pages_changed == 20 &&
		r.max_changed == 24 && r.peak_pages == 32 && r.binary > 0
	);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM binaries WHERE id=? AND validation=0 AND domain='images' AND"
			" sha256=?",
			"ls", r.binary, sha
		) == 1
	);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM jobs WHERE stage='static' AND ref=?", "l", r.binary
		) == 1
	);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT q FROM runs_dyn WHERE id=? AND input='adapt:imgtool/s' AND sem=1", "l",
			r.run_dyn
		) == 4
	);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM snapshots WHERE run_dyn=? AND ladder=5 AND validation=0",
			"l", r.run_dyn
		) == 3
	);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM snapshots c JOIN snapshots p ON p.id=c.parent WHERE c.run_dyn=?"
			" AND p.run_dyn=c.run_dyn",
			"l", r.run_dyn
		) == 2
	);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM jobs j JOIN snapshots s ON s.id=j.ref WHERE j.stage='price' AND"
			" s.run_dyn=?",
			"l", r.run_dyn
		) == 3
	);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM spool_files f JOIN snapshots s ON s.id=f.owner_id WHERE"
			" f.owner_kind='snapshot' AND f.uploaded=0 AND s.run_dyn=?",
			"l", r.run_dyn
		) == 3
	);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM spool_files WHERE owner_kind='adapt-out' AND owner_id=? AND"
			" uploaded=1 AND r2_key='none:adapt-scratch' AND path LIKE '%manifest.json'",
			"l", r.workload
		) == 1
	);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM workloads WHERE id=? AND wfamily='fam-imgtool' AND ok=1 AND q=4 "
			"AND"
			" provenance='source-built' AND host='node' AND verified=1 AND max_changed=24 AND "
			"peak_pages=32",
			"l", r.workload
		) == 1
	);
	CHECK(dm_db_i64(db, -1, "SELECT COALESCE(q,0) FROM binaries WHERE id=?", "l", r.binary) == 0);
	snprintf(p, sizeof p, "%s/keep/adapt/imgtool-s-%lld.json", root, (long long) r.workload);
	CHECK(access(p, R_OK) == 0);
	int64_t runs = 0, bins = 0;
	CHECK(dm_q_requalify(db, &runs, &bins, &e) == DM_OK);
	CHECK(dm_db_i64(db, 0, "SELECT q FROM runs_dyn WHERE id=?", "l", r.run_dyn) == 4);

	// an output that differs from the golden file turns ok off, whatever the adapter said
	char d2[800];
	snprintf(d2, sizeof d2, "%s/adapt/1/w2", spool);
	snprintf(p, sizeof p, "%s/mem/0000-init.mem", d2);
	image(p, 32, 1, 1);
	snprintf(p, sizeof p, "%s/mem/0001-done.mem", d2);
	image(p, 32, 30, 5);
	puts_at(d2, "out/result.txt", "41 rows\n");
	manifest(
		d2, "imgtool", "m", sha, 1, ",{\"seq\":1,\"name\":\"done\",\"file\":\"mem/0001-done.mem\"}",
		",\"compare\":\"sha256\",\"output\":\"out/result.txt\",\"golden\":\"golden/s.sha256\"", ""
	);
	dm_adapt_result r2;
	CHECK(
		dm_adapt_ingest(db, d2, 1, 0, &r2, &e) == DM_OK && r2.verified == -1 && r2.sem == 0 &&
		r2.q == 2 && r2.binary == r.binary
	);
	CHECK(dm_db_i64(db, 0, "SELECT ok FROM workloads WHERE id=?", "l", r2.workload) == 0);

	// a self-reported pass with few pages is Q2, sem 2
	char d5[800];
	snprintf(d5, sizeof d5, "%s/adapt/1/w5", spool);
	snprintf(p, sizeof p, "%s/mem/0000-init.mem", d5);
	image(p, 4, 1, 1);
	snprintf(p, sizeof p, "%s/mem/0001-done.mem", d5);
	image(p, 4, 2, 5);
	manifest(
		d5, "imgtool", "l", sha, 1, ",{\"seq\":1,\"name\":\"done\",\"file\":\"mem/0001-done.mem\"}",
		"", ""
	);
	CHECK(
		dm_adapt_ingest(db, d5, 1, 0, &r2, &e) == DM_OK && r2.q == 2 && r2.sem == 2 &&
		r2.verified == 0
	);

	// a job for another adapter refuses the manifest; a directory outside the spool is refused
	dm_db_run(
		db, "INSERT INTO adapt_jobs(id, adapter, size, profile) VALUES(50, 'other', 's', 0)", ""
	);
	CHECK(
		dm_adapt_ingest(db, d5, 1, 50, &r2, &e) == DM_EINVAL && strstr(e.msg, "the job is other/s")
	);
	char outside[800];
	snprintf(outside, sizeof outside, "%s/keep", root);
	CHECK(dm_adapt_ingest(db, outside, 1, 0, &r2, &e) == DM_EREFUSE);

	// production provenance stays in the validation group
	char d4[800], pj[1024];
	snprintf(d4, sizeof d4, "%s/adapt/1/w4", spool);
	snprintf(p, sizeof p, "%s/mem/0000-init.mem", d4);
	image(p, 1, 1, 1);
	snprintf(
		pj, sizeof pj,
		"{\"version\":1,\"adapter\":\"drupal\",\"size\":\"s\",\"family\":\"drupflare\","
		"\"domain\":\"web-apps\",\"provenance\":\"production\",\"host\":{\"name\":\"node\"},"
		"\"module_sha256\":\"%s\","
		"\"boundaries\":[{\"seq\":0,\"name\":\"boot\",\"file\":\"mem/0000-init.mem\"}],"
		"\"correctness\":{\"ok\":true,\"check\":\"page renders\"},\"metrics\":{}}",
		sha
	);
	puts_at(d4, "manifest.json", pj);
	dm_adapt_result r4;
	CHECK(dm_adapt_ingest(db, d4, 1, 0, &r4, &e) == DM_OK);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM snapshots WHERE run_dyn=? AND validation=1", "l",
			r4.run_dyn
		) == 1
	);

	// unknown module and no module.wasm
	char d3[800];
	snprintf(d3, sizeof d3, "%s/adapt/1/w3", spool);
	snprintf(p, sizeof p, "%s/mem/0000-init.mem", d3);
	image(p, 1, 1, 1);
	manifest(
		d3, "ghost", "s", "1111111111111111111111111111111111111111111111111111111111111111", 1, "",
		"", ""
	);
	CHECK(
		dm_adapt_ingest(db, d3, 1, 0, &r2, &e) == DM_EINVAL && strstr(e.msg, "not in the corpus")
	);

	dm_buf rep = {0};
	dm_db_run(db, "INSERT INTO adapters(id, json) VALUES('imgtool', '{}')", "");
	CHECK(
		dm_report_build(db, 0, 0, &rep) == DM_OK && rep.p &&
		strstr((char*) rep.p, "## Adapter workloads") &&
		strstr((char*) rep.p, "Q4 workload families 1")
	);
	dm_buf_free(&rep);
	// a second Q4 workload family on the same binary family: two by workload family, one by binary
	// family
	dm_db_run(db, "UPDATE binaries SET family=77 WHERE id=?", "l", r.binary);
	dm_db_run(
		db,
		"INSERT INTO workloads(adapter, size, run_dyn, binary, wfamily, ok, q) "
		"VALUES('imgtool','x',9001,?,"
		"'fam-imgtool-2',1,4)",
		"l", r.binary
	);
	CHECK(dm_report_build(db, 0, 0, &rep) == DM_OK && rep.p);
	CHECK(
		rep.p &&
		strstr((char*) rep.p, "counted apart: 2 (target 150); the same runs by binary family: 1,")
	);
	dm_buf_free(&rep);
	dm_db_close(db);
}

// v2: a runtime and a library module, one shared guest heap, counters at every boundary and a
// scaffold memory that is never priced; a numeric-tolerance check
static void test_v2(void) {
	dm_db* db = open_fresh("v2");
	char sha[65], d[800], p[900], js[4096];
	mod_sha(sha);
	snprintf(d, sizeof d, "%s/adapt/2/v2", spool);
	for (int i = 0; i < 3; i++) {
		snprintf(p, sizeof p, "%s/mem/%04d-heap.mem", d, i);
		image(p, 32, 1 + i * 10, (uint8_t) (i + 1));
		snprintf(p, sizeof p, "%s/mem/%04d-cnt.counters", d, i);
		image(p, 1, 1, (uint8_t) (i + 1));
	}
	snprintf(p, sizeof p, "%s/mem/scaffold.bin", d);
	image(p, 1, 1, 9);
	snprintf(p, sizeof p, "%s/module.wasm", d);
	put(p, MOD, sizeof MOD);
	puts_at(d, "out/values.json", "[1.0, 2.0000001, 3]");
	char adir[800];
	snprintf(adir, sizeof adir, "%s/adapters/py-numpy", root);
	puts_at(adir, "golden/s.json", "[1, 2, 3]");
	snprintf(
		js, sizeof js,
		"{\"version\":2,\"adapter\":\"py-numpy\",\"size\":\"s\",\"family\":\"numpy\",\"domain\":"
		"\"numeric\","
		"\"provenance\":\"pyodide\",\"host\":{\"name\":\"pyodide\"},"
		"\"modules\":[{\"id\":\"python\",\"sha256\":\"%s\",\"role\":\"runtime\"},"
		"{\"id\":\"numpy\",\"sha256\":"
		"\"2222222222222222222222222222222222222222222222222222222222222222\",\"role\":\"library\"}"
		"],"
		"\"memories\":[{\"id\":\"heap\",\"module\":\"python\",\"index\":0,\"kind\":\"guest\","
		"\"shared\":true},"
		"{\"id\":\"cnt\",\"module\":\"python\",\"index\":1,\"kind\":\"counters\"},"
		"{\"id\":\"glue\",\"module\":\"numpy\",\"index\":0,\"kind\":\"scaffold\"}],"
		"\"boundaries\":["
		"{\"seq\":0,\"name\":\"init\",\"files\":{\"heap\":\"mem/0000-heap.mem\",\"cnt\":\"mem/"
		"0000-cnt.counters\",\"glue\":\"mem/scaffold.bin\"}},"
		"{\"seq\":1,\"name\":\"work\",\"files\":{\"heap\":\"mem/0001-heap.mem\",\"cnt\":\"mem/"
		"0001-cnt.counters\"}},"
		"{\"seq\":2,\"name\":\"done\",\"t_ms\":40,\"files\":{\"heap\":\"mem/"
		"0002-heap.mem\",\"cnt\":\"mem/0002-cnt.counters\"}}],"
		"\"identity\":{\"runtime_family\":\"cpython\",\"library_family\":\"numpy\",\"workload\":"
		"\"matmul\"},"
		"\"correctness\":{\"ok\":true,\"check\":\"values\",\"compare\":\"numeric-tolerance\","
		"\"output\":\"out/values.json\","
		"\"golden\":\"golden/s.json\",\"tolerance\":1e-6},\"metrics\":{}}",
		sha
	);
	puts_at(d, "manifest.json", js);
	dm_adapt_result r;
	dm_error e;
	CHECK(dm_adapt_ingest(db, d, 1, 0, &r, &e) == DM_OK);
	CHECK(
		r.verified == 1 && r.q == 4 && r.nsnaps == 3 && r.pages_changed == 21 && r.max_changed == 21
	);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM snapshots WHERE run_dyn=? AND ladder=5", "l", r.run_dyn
		) == 3
	);
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM workloads WHERE id=? AND identity LIKE '%cpython%' AND profile=1",
			"l", r.workload
		) == 1
	);
	snprintf(
		p, sizeof p, "%s/keep/m13/counters/w%lld/0001-work-cnt.bin", root, (long long) r.workload
	);
	CHECK(access(p, R_OK) == 0);
	// the scaffold file and the counters are scratch, never snapshots
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM spool_files WHERE owner_kind='snapshot' AND (path LIKE "
			"'%scaffold%'"
			" OR path LIKE '%.counters')",
			""
		) == 0
	);

	// out of tolerance fails the check
	puts_at(d, "out/values.json", "[1.0, 2.1, 3]");
	dm_adapt_manifest* m = dm_adapt_manifest_new();
	char why[160], ad[800];
	snprintf(ad, sizeof ad, "%s/adapters", root);
	CHECK(
		dm_adapt_manifest_load(d, m, &e) == DM_OK && dm_adapt_verify(m, ad, why, sizeof why) == -1
	);
	dm_adapt_manifest_free(m);
	free(m);

	// a guest memory owned by a module that is neither known nor shipped is refused
	char d2[800];
	snprintf(d2, sizeof d2, "%s/adapt/2/v2b", spool);
	snprintf(p, sizeof p, "%s/mem/0000-heap.mem", d2);
	image(p, 1, 1, 1);
	snprintf(
		js, sizeof js,
		"{\"version\":2,\"adapter\":\"lib\",\"size\":\"s\",\"family\":\"x\",\"domain\":\"numeric\","
		"\"provenance\":\"npm\","
		"\"host\":{\"name\":\"node\"},\"modules\":[{\"id\":\"a\",\"sha256\":\"%s\"},"
		"{\"id\":\"b\",\"sha256\":"
		"\"3333333333333333333333333333333333333333333333333333333333333333\"}],"
		"\"memories\":[{\"id\":\"h\",\"module\":\"b\",\"index\":0}],"
		"\"boundaries\":[{\"seq\":0,\"name\":\"init\",\"files\":{\"h\":\"mem/0000-heap.mem\"}}],"
		"\"correctness\":{\"ok\":true,\"check\":\"x\"},\"metrics\":{}}",
		sha
	);
	puts_at(d2, "manifest.json", js);
	CHECK(
		dm_adapt_ingest(db, d2, 1, 0, &r, &e) == DM_EINVAL && strstr(e.msg, "neither in the corpus")
	);
	// an undeclared memory in a boundary is refused
	snprintf(
		js, sizeof js,
		"{\"version\":2,\"adapter\":\"lib\",\"size\":\"s\",\"family\":\"x\",\"domain\":\"numeric\","
		"\"provenance\":\"npm\","
		"\"host\":{\"name\":\"node\"},\"modules\":[{\"id\":\"a\",\"sha256\":\"%s\"}],"
		"\"memories\":[{\"id\":\"h\",\"module\":\"a\",\"index\":0}],"
		"\"boundaries\":[{\"seq\":0,\"name\":\"init\",\"files\":{\"zz\":\"mem/0000-heap.mem\"}}],"
		"\"correctness\":{\"ok\":true,\"check\":\"x\"},\"metrics\":{}}",
		sha
	);
	puts_at(d2, "manifest.json", js);
	CHECK(loads(d2) == DM_EINVAL);
	dm_db_close(db);
}

static void adapter_json(const char* id, const char* body) {
	char p[800];
	snprintf(p, sizeof p, "%s/adapters/%s/adapter.json", root, id);
	put(p, body, strlen(body));
}

static void test_sync_and_claim(void) {
	dm_db* db = open_fresh("sync");
	adapter_json(
		"a1",
		"{\"id\":\"a1\",\"family\":\"f1\",\"domain\":\"images\",\"profile\":true,\"expected_q\":4,"
		"\"sizes\":{\"s\":{\"est_s\":20,\"est_mb\":50},\"m\":{\"est_s\":60,\"est_mb\":100}}}"
	);
	adapter_json(
		"a2", "{\"id\":\"a2\",\"family\":\"f2\",\"domain\":\"images\",\"expected_q\":4,"
			  "\"sizes\":{\"s\":{\"est_s\":20,\"est_mb\":50}}}"
	);
	adapter_json(
		"b1", "{\"id\":\"b1\",\"family\":\"f3\",\"domain\":\"games\",\"runner\":\"browser\","
			  "\"sizes\":{\"s\":{\"est_s\":20,\"est_mb\":50}}}"
	);
	adapter_json("_skip", "{\"id\":\"_skip\",\"sizes\":{\"s\":{}}}");
	adapter_json("a3", "{\"id\":\"not-a3\",\"sizes\":{\"s\":{}}}");
	char dir[800];
	snprintf(dir, sizeof dir, "%s/adapters", root);
	int na = 0, nj = 0;
	dm_error e;
	// the browser adapter registers but gets no daemon jobs
	CHECK(dm_adapt_sync(db, dir, &na, &nj, &e) == DM_OK && na == 3 && nj == 4);
	CHECK(dm_adapt_sync(db, dir, &na, &nj, &e) == DM_OK && na == 3 && nj == 0);
	double p1 = 0, p2 = 0;
	char b[64];
	if (!dm_db_str(db, b, sizeof b, "SELECT prio FROM adapters WHERE id='a1'", "")) p1 = atof(b);
	if (!dm_db_str(db, b, sizeof b, "SELECT prio FROM adapters WHERE id='a2'", "")) p2 = atof(b);
	CHECK(p1 > p2 && p2 > 0);
	dm_db_run(
		db,
		"INSERT INTO workloads(adapter, size, wfamily, domain, ok, q) "
		"VALUES('a1','s','f1','images',1,4)",
		""
	);
	dm_adapt_reprioritize(db);
	if (!dm_db_str(db, b, sizeof b, "SELECT prio FROM adapters WHERE id='a1'", "")) p1 = atof(b);
	CHECK(p1 < p2);

	dm_cfg cfg;
	dm_cfg_defaults(&cfg);
	cfg.adapt_parallel = 1;
	dm_job j1, j2;
	memset(&j1, 0, sizeof j1);
	memset(&j2, 0, sizeof j2);
	snprintf(j1.owner, sizeof j1.owner, "t1");
	snprintf(j2.owner, sizeof j2.owner, "t2");
	CHECK(dm_adapt_claim(NULL, db, &cfg, &j1) == 1);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM adapt_jobs WHERE id=? AND adapter='a2'", "l", j1.ref
		) == 1
	);
	CHECK(dm_adapt_claim(NULL, db, &cfg, &j2) == 0);
	cfg.adapt_parallel = 2;
	CHECK(dm_adapt_claim(NULL, db, &cfg, &j2) == 1);
	CHECK(dm_db_i64(db, 0, "SELECT profile FROM adapt_jobs WHERE id=?", "l", j2.ref) == 0);

	// the first claim stored the signature; nothing changed, so no sync; a new adapter is picked up
	uint64_t s1 = dm_adapt_signature(dir);
	CHECK(s1 != 0 && s1 == dm_adapt_signature(dir));
	CHECK(dm_adapt_autosync(db, dir, &na, &nj, &e) == 0 && na == 0);
	adapter_json(
		"a4", "{\"id\":\"a4\",\"family\":\"f4\",\"domain\":\"images\",\"sizes\":{\"s\":{\"est_s\":"
			  "5,\"est_mb\":10}}}"
	);
	CHECK(dm_adapt_signature(dir) != s1);
	CHECK(dm_adapt_autosync(db, dir, &na, &nj, &e) == 1 && na == 4 && nj == 1);
	CHECK(dm_adapt_autosync(db, dir, &na, &nj, &e) == 0);
	adapter_json("_skip", "{\"id\":\"_skip\",\"sizes\":{\"s\":{\"est_s\":1}}}");
	CHECK(dm_adapt_autosync(db, dir, &na, &nj, &e) == 0);
	CHECK(dm_adapt_signature("/nonexistent-adapters") == 0);
	// "profile": "all" instruments every size, true only the smallest (a1: s, not m)
	adapter_json(
		"a5", "{\"id\":\"a5\",\"family\":\"f5\",\"domain\":\"images\",\"profile\":\"all\","
			  "\"sizes\":{\"s\":{\"est_s\":5},\"m\":{\"est_s\":9},\"l\":{\"est_s\":20}}}"
	);
	CHECK(dm_adapt_sync(db, dir, &na, &nj, &e) == DM_OK && na == 5 && nj == 6);
	CHECK(
		dm_db_i64(db, 0, "SELECT count(*) FROM adapt_jobs WHERE adapter='a5' AND profile=1", "") ==
		3
	);
	char sz[16] = "";
	dm_db_str(
		db, sz, sizeof sz,
		"SELECT group_concat(size) FROM adapt_jobs WHERE adapter='a1' AND profile=1", ""
	);
	CHECK(!strcmp(sz, "s"));
	// a profile job whose adapter names no module sha256 is discarded, never retried
	char dbp[800];
	snprintf(dbp, sizeof dbp, "%s/state/sync.db", root);
	dm_sched* s = dm_sched_new(dbp);
	dm_job jp;
	memset(&jp, 0, sizeof jp);
	jp.ref = dm_db_i64(db, 0, "SELECT id FROM adapt_jobs WHERE adapter='a1' AND profile=1", "");
	CHECK(
		jp.ref > 0 && s && dm_adapt_run(s, db, &jp, &e) == DM_EDISCARD &&
		strstr(e.msg, "no module sha256")
	);
	dm_sched_free(s);
	dm_db_close(db);
}

static void test_argv(void) {
	char *av[96], buf[16384];
	int n = dm_adapt_argv(
		"/r", "sqljs", "m", "/r/spool/adapt/1/x", NULL, "folio-adapt-1-2", 1, av, 96, buf,
		sizeof buf
	);
	CHECK(n > 10 && !strcmp(av[0], "docker") && !strcmp(av[n - 1], "/out") && av[n] == NULL);
	int net = 0, user = 0, prof = 0, run = 0, rt = 0, caps = 0, nnp = 0;
	for (int i = 0; i < n; i++) {
		if (!strcmp(av[i], "--network") && !strcmp(av[i + 1], "none")) net = 1;
		if (!strcmp(av[i], "--cap-drop") && !strcmp(av[i + 1], "ALL")) caps = 1;
		if (!strcmp(av[i], "--security-opt") && !strcmp(av[i + 1], "no-new-privileges")) nnp = 1;
		if (!strcmp(av[i], "-u")) user = 1;
		if (strstr(av[i], "/p/module.wasm")) prof = 1;
		if (!strcmp(av[i], "/a/sqljs/run")) run = 1;
		if (!strcmp(av[i], "/r/runtimes:/opt/folio:ro")) rt = 1;
	}
	CHECK(net && !user && !prof && run && rt && caps && nnp);
	n = dm_adapt_argv("/r", "sqljs", "m", "/o", "/o.instr.wasm", "n", 0, av, 96, buf, sizeof buf);
	user = prof = 0;
	for (int i = 0; i < n; i++) {
		if (!strcmp(av[i], "-u")) user = 1;
		if (!strcmp(av[i], "/o.instr.wasm:/p/module.wasm:ro")) prof = 1;
	}
	CHECK(n > 10 && user && prof);
	CHECK(dm_adapt_argv("/r", "x", "s", "/o", NULL, "n", 1, av, 8, buf, sizeof buf) == 0);
}

// synthetic modules hold at most one dyn slot at a time
static void test_synthetic_cap(void) {
	dm_db* db = open_fresh("syncap");
	dm_db_run(
		db,
		"INSERT INTO binaries(id, sha256, size, family, domain) VALUES(1,'s1',1,1,'synthetic'),"
		" (2,'s2',1,2,'synthetic'), (3,'r3',1,3,'mixed')",
		""
	);
	dm_db_run(
		db,
		"INSERT INTO jobs(stage, ref, status) VALUES('dyn',1,'running'), ('dyn',2,'pending'),"
		" ('dyn',3,'pending')",
		""
	);
	dm_cfg cfg;
	dm_cfg_defaults(&cfg);
	dm_job j;
	memset(&j, 0, sizeof j);
	snprintf(j.owner, sizeof j.owner, "t");
	CHECK(dm_claim_dyn(NULL, db, &cfg, &j) == 1 && j.ref == 3);
	CHECK(dm_claim_dyn(NULL, db, &cfg, &j) == 0);
	dm_db_run(db, "UPDATE jobs SET status='done' WHERE ref=1", "");
	CHECK(dm_claim_dyn(NULL, db, &cfg, &j) == 1 && j.ref == 2);
	dm_db_close(db);
}

static void test_keep_log(void) {
	char log[800], kept[1024], again[1024];
	dm_error e;
	snprintf(log, sizeof log, "%s/spool/adapt/1/9-1/run.log", root);
	size_t n = DM_ADAPT_LOG_TAIL + 5000;
	char* b = malloc(n);
	for (size_t i = 0; i < n; i++) b[i] = (char) ('a' + i % 26);
	put(log, b, n);
	CHECK(dm_adapt_keep_log(log, "wasi-x", "s", 1, kept, sizeof kept, &e) == DM_OK);
	CHECK(strstr(kept, "/keep/adapt/failed/wasi-x-s-profile.log") != NULL);
	dm_buf k = {0};
	CHECK(dm_read_file(kept, &k, 0, &e) == DM_OK && k.n == DM_ADAPT_LOG_TAIL);
	CHECK(!memcmp(k.p, b + 5000, DM_ADAPT_LOG_TAIL));
	dm_buf_free(&k);
	put(log, "boom\n", 5);
	CHECK(dm_adapt_keep_log(log, "wasi-x", "m", 0, again, sizeof again, &e) == DM_OK);
	CHECK(dm_read_file(again, &k, 0, &e) == DM_OK && k.n == 5 && !memcmp(k.p, "boom\n", 5));
	dm_buf_free(&k);
	snprintf(log, sizeof log, "%s/spool/adapt/1/9-1/missing.log", root);
	CHECK(dm_adapt_keep_log(log, "wasi-x", "l", 0, again, sizeof again, &e) == DM_EIO);
	free(b);
}

static void test_hydrate(void) {
	dm_db* db = open_fresh("hydrate");
	char dir[800], p[900], st[900];
	dm_error e;
	snprintf(dir, sizeof dir, "%s/adapters", root);
	// the fake script answers from a mode file: ok, fail or lock
	snprintf(p, sizeof p, "%s/tools/hydrate.sh", dir);
	const char* sh =
		"mode=$(cat \"$(dirname \"$0\")/mode\")\n"
		"case $mode in\n"
		"ok) echo "
		"'{\"id\":\"'$1'\",\"ok\":true,\"step\":\"done\",\"error\":\"\",\"seconds\":3,\"bytes\":"
		"4096}' > \"$2\" ;;\n"
		"fail) echo '{\"id\":\"'$1'\",\"ok\":false,\"step\":\"install\",\"error\":\"wasm-pack: not "
		"found\"}' > \"$2\"; exit 1 ;;\n"
		"lock) echo '{\"id\":\"'$1'\",\"ok\":false,\"step\":\"lock\",\"error\":\"\"}' > \"$2\"; "
		"exit 1 ;;\n"
		"reject) echo '{\"id\":\"'$1'\",\"ok\":false,\"step\":\"reject\",\"error\":\"needs "
		"wasm-pack\"}' > \"$2\";"
		" exit 1 ;;\n"
		"gone) echo '{\"id\":\"'$1'\",\"ok\":false,\"step\":\"clone\",\"error\":\"fatal: could not "
		"read Username\"}'"
		" > \"$2\"; exit 1 ;;\n"
		"esac\n";
	put(p, sh, strlen(sh));
	snprintf(st, sizeof st, "%s/tools/mode", dir);
	adapter_json(
		"h1", "{\"id\":\"h1\",\"family\":\"fh\",\"domain\":\"images\",\"hydrate\":true,"
			  "\"sizes\":{\"s\":{\"est_s\":5,\"est_mb\":10}}}"
	);
	int na, nj;
	CHECK(dm_adapt_sync(db, dir, &na, &nj, &e) == DM_OK);
	int64_t h = dm_db_i64(db, 0, "SELECT id FROM hydrate WHERE adapter='h1'", "");
	CHECK(
		h > 0 &&
		dm_db_i64(db, 0, "SELECT count(*) FROM jobs WHERE stage='hydrate' AND ref=?", "l", h) == 1
	);
	CHECK(
		dm_adapt_sync(db, dir, &na, &nj, &e) == DM_OK &&
		dm_db_i64(db, 0, "SELECT count(*) FROM jobs WHERE stage='hydrate'", "") == 1
	);
	const char* adapt_status = "SELECT status FROM jobs WHERE stage='adapt' AND ref IN"
							   " (SELECT id FROM adapt_jobs WHERE adapter='h1')";
	dm_cfg cfg;
	dm_cfg_defaults(&cfg);
	cfg.adapt_parallel = 4;
	dm_job a;
	memset(&a, 0, sizeof a);
	snprintf(a.owner, sizeof a.owner, "t");
	// adapt waits while hydrate is pending
	dm_db_run(
		db,
		"UPDATE jobs SET status='done' WHERE stage='adapt' AND ref NOT IN"
		" (SELECT id FROM adapt_jobs WHERE adapter='h1')",
		""
	);
	CHECK(dm_adapt_claim(NULL, db, &cfg, &a) == 0);

	dm_job j;
	memset(&j, 0, sizeof j);
	j.ref = h;
	put(st, "lock", 4);
	CHECK(dm_hydrate_run(NULL, db, &j, &e) == DM_OK && j.release_s == 600);
	CHECK(
		dm_db_i64(
			db, 0, "SELECT count(*) FROM hydrate WHERE status='waiting' AND step='lock'", ""
		) == 1
	);
	j.release_s = 0;
	put(st, "fail", 4);
	CHECK(
		dm_hydrate_run(NULL, db, &j, &e) == DM_ESUB &&
		strstr(e.msg, "failed at install: wasm-pack: not found")
	);
	char s[64] = "";
	dm_db_str(db, s, sizeof s, adapt_status, "");
	CHECK(!strcmp(s, "discarded"));
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM jobs WHERE stage='adapt' AND error='hydrate failed at install'",
			""
		) == 1
	);
	// pended again, it waits while its hydrate can retry and is discarded once hydrate cannot
	const char* repend =
		"UPDATE jobs SET status='pending', error=NULL WHERE stage='adapt' AND ref IN"
		" (SELECT id FROM adapt_jobs WHERE adapter='h1')";
	dm_db_run(db, repend, "");
	CHECK(dm_adapt_claim(NULL, db, &cfg, &a) == 0);
	dm_db_str(db, s, sizeof s, adapt_status, "");
	CHECK(!strcmp(s, "pending"));
	dm_db_run(db, "UPDATE jobs SET status='discarded' WHERE stage='hydrate'", "");
	CHECK(dm_adapt_claim(NULL, db, &cfg, &a) == 0);
	dm_db_str(db, s, sizeof s, adapt_status, "");
	CHECK(!strcmp(s, "discarded"));
	CHECK(
		dm_db_i64(
			db, 0,
			"SELECT count(*) FROM jobs WHERE stage='adapt' AND error="
			"'hydrate failed at install: wasm-pack: not found'",
			""
		) == 1
	);
	snprintf(p, sizeof p, "%s/keep/hydrate/h1.json", root);
	CHECK(access(p, F_OK) == 0);
	// a module hydrate cannot build, and a repository that is gone, are deliberate rejections
	put(st, "reject", 6);
	CHECK(dm_hydrate_run(NULL, db, &j, &e) == DM_EDISCARD && strstr(e.msg, "failed at reject"));
	put(st, "gone", 4);
	CHECK(dm_hydrate_run(NULL, db, &j, &e) == DM_EDISCARD && strstr(e.msg, "failed at clone"));
	put(st, "fail", 4);
	CHECK(dm_hydrate_run(NULL, db, &j, &e) == DM_ESUB);
	put(st, "ok", 2);
	CHECK(dm_hydrate_run(NULL, db, &j, &e) == DM_OK);
	dm_db_str(db, s, sizeof s, adapt_status, "");
	CHECK(!strcmp(s, "pending"));
	CHECK(dm_db_i64(db, 0, "SELECT bytes FROM hydrate WHERE id=?", "l", h) == 4096);
	CHECK(dm_adapt_claim(NULL, db, &cfg, &a) == 1);
	dm_db_run(db, "UPDATE hydrate SET adapter='../x' WHERE id=?", "l", h);
	CHECK(dm_hydrate_run(NULL, db, &j, &e) == DM_EINVAL);
	dm_db_close(db);
}

int main(void) {
	make_root(root, sizeof root);
	snprintf(spool, sizeof spool, "%s", dm_spool_root());
	char logs[700];
	snprintf(logs, sizeof logs, "%s/logs", root);
	dm_log_init(logs);
	test_q();
	test_manifest_rules();
	test_ingest();
	test_v2();
	test_sync_and_claim();
	test_argv();
	test_synthetic_cap();
	test_keep_log();
	test_hydrate();
	return t_done("test_adapt");
}
