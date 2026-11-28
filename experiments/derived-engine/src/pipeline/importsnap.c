#include "cJSON.h"
#include "ctl.h"
#include "gen.h"
#include "log.h"
#include "safeio.h"
#include "stage.h"
#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SNAP_MAX (1200u << 20)

static dm_db* open_db(void) {
	char p[PATH_MAX];
	dm_error e;
	dm_db* db = NULL;
	dm_path(p, sizeof p, "state/engine.db");
	if (dm_db_open(p, &db, &e)) {
		fprintf(stderr, "db: %s\n", e.msg);
		return NULL;
	}
	return db;
}

static const char* flag_val(int argc, char** argv, const char* flag) {
	for (int i = 0; i < argc - 1; i++)
		if (strcmp(argv[i], flag) == 0) return argv[i + 1];
	return NULL;
}

static int label_ok(const char* l) {
	size_t n = strlen(l);
	if (n == 0 || n > 48 || l[0] == '.') return 0;
	for (; *l; l++)
		if (!isalnum((unsigned char) *l) && *l != '.' && *l != '-' && *l != '_') return 0;
	return 1;
}

// #region manifest

// ledger manifests (Drupflare) keep the layout facts under "layout" as well
static const cJSON* manifest_item(const cJSON* j, const char* key) {
	const cJSON* v = cJSON_GetObjectItemCaseSensitive(j, key);
	if (v) return v;
	const cJSON* layout = cJSON_GetObjectItemCaseSensitive(j, "layout");
	return cJSON_IsObject(layout) ? cJSON_GetObjectItemCaseSensitive(layout, key) : NULL;
}

static int manifest_num(const cJSON* j, const char* key, int* has, uint64_t* out, dm_error* err) {
	const cJSON* v = manifest_item(j, key);
	if (!v) return 0;
	if (!cJSON_IsNumber(v) || v->valuedouble < 0 || v->valuedouble > 4294967295.0 ||
		(double) (uint64_t) v->valuedouble != v->valuedouble)
		return dm_err_set(
			err, DM_EINVAL, "manifest.json: %s must be a whole number below 2^32", key
		);
	*has = 1;
	*out = (uint64_t) v->valuedouble;
	return 0;
}

// a manifest file: 1 when valid, 0 when absent, a negative code when malformed
int dm_manifest_file(const char* p, dm_alloc_hint* h, dm_error* err) {
	memset(h, 0, sizeof *h);
	struct stat sb;
	if (stat(p, &sb) != 0) return 0;
	dm_buf b = {0};
	int rc = dm_read_file(p, &b, 1u << 20, err);
	if (rc) {
		dm_buf_free(&b);
		return rc;
	}
	char* txt = malloc(b.n + 1);
	if (!txt) {
		dm_buf_free(&b);
		return dm_err_set(err, DM_ENOMEM, "manifest.json: out of memory");
	}
	memcpy(txt, b.p, b.n);
	txt[b.n] = 0;
	dm_buf_free(&b);
	cJSON* j = cJSON_Parse(txt);
	free(txt);
	if (!j || !cJSON_IsObject(j)) {
		cJSON_Delete(j);
		return dm_err_set(err, DM_EINVAL, "manifest.json is not a JSON object");
	}
	rc = manifest_num(j, "heap_base", &h->has_heap_base, &h->heap_base, err);
	if (!rc) rc = manifest_num(j, "brk", &h->has_brk, &h->brk, err);
	if (!rc) rc = manifest_num(j, "stack_lo", &h->has_stack, &h->stack_lo, err);
	if (!rc) rc = manifest_num(j, "stack_hi", &h->has_stack, &h->stack_hi, err);
	if (!rc) rc = manifest_num(j, "mstate", &h->has_mstate, &h->mstate, err);
	if (!rc) rc = manifest_num(j, "malloc_alignment", &h->has_align, &h->malloc_alignment, err);
	uint64_t al = h->malloc_alignment;
	if (!rc && h->has_align && (al == 0 || (al & (al - 1))))
		rc = dm_err_set(err, DM_EINVAL, "manifest.json: malloc_alignment must be a power of two");
	cJSON_Delete(j);
	return rc ? rc : 1;
}

// manifest.json in a directory: the manifest of every snapshot in it that has none of its own
int dm_manifest_load(const char* dir, dm_alloc_hint* h, dm_error* err) {
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s/manifest.json", dir);
	return dm_manifest_file(p, h, err);
}

// <stem>.manifest.json beside a raw <stem>.mem wins over the directory's manifest.json
static int snapshot_manifest(const char* snap_path, dm_alloc_hint* h, dm_error* err) {
	size_t n = strlen(snap_path);
	char p[PATH_MAX];
	if (n > 4 && strcmp(snap_path + n - 4, ".mem") == 0) {
		snprintf(p, sizeof p, "%.*s.manifest.json", (int) (n - 4), snap_path);
		struct stat sb;
		if (stat(p, &sb) == 0) return dm_manifest_file(p, h, err);
	}
	snprintf(p, sizeof p, "%s", snap_path);
	char* slash = strrchr(p, '/');
	if (slash)
		*slash = 0;
	else
		snprintf(p, sizeof p, ".");
	return dm_manifest_load(p, h, err);
}

// the recognizer for one snapshot, with the manifest beside it when one is recorded; a manifest
// that disagrees with the walk is recorded as mode "refused" with no map, and the job carries on
int dm_alloc_recognize_snapshot(
	const char* snap_path, const dm_mem* m, const dm_static* s, dm_alloc_map* out, dm_error* err
) {
	dm_alloc_hint h;
	dm_error me = {0};
	int present = snapshot_manifest(snap_path, &h, &me);
	if (present == 0) return dm_alloc_recognize(m, s, out, err);
	if (present < 0) {
		dm_log(DM_LOG_WARN, "alloc %s: %s", snap_path, me.msg);
		present = 0;
	}
	if (!present) return dm_alloc_recognize(m, s, out, err);
	int rc = dm_alloc_recognize_hint(m, s, &h, out, err);
	if (rc != DM_EREFUSE) return rc;
	const char* why = err && err->msg[0] ? err->msg : "manifest refused";
	dm_log(DM_LOG_WARN, "alloc %s: %s", snap_path, why);
	memset(out, 0, sizeof *out);
	strcpy(out->family, "none");
	strcpy(out->mode, "refused");
	return DM_OK;
}

// #endregion

// #region gen-synthetic

// derived gen-synthetic <n> [--seed S] [--label L]: n seeded modules into keep/import/<label>/
// (default label synthetic) and a local source with domain synthetic; the ground truth goes to
// keep/synthetic/truth/
int dm_gen_synthetic_main(int argc, char** argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: gen-synthetic <n> [--seed S] [--label L]\n");
		return 1;
	}
	int n = atoi(argv[1]);
	const char* sv = flag_val(argc, argv, "--seed");
	const char* label = flag_val(argc, argv, "--label");
	uint64_t seed = sv ? strtoull(sv, NULL, 10) : 1;
	if (!label) label = "synthetic";
	if (n < 1 || n > 10000 || !label_ok(label)) {
		fprintf(stderr, "gen-synthetic: n must be 1..10000 and the label [A-Za-z0-9._-]\n");
		return 1;
	}
	char dest[PATH_MAX], truth_dir[PATH_MAX];
	dm_error e;
	snprintf(dest, sizeof dest, "%s/keep/import/%s", dm_root(), label);
	snprintf(truth_dir, sizeof truth_dir, "%s/keep/synthetic/truth", dm_root());
	if (dm_mkdir_p(dest, &e) || dm_mkdir_p(truth_dir, &e)) {
		fprintf(stderr, "%s\n", e.msg);
		return 1;
	}
	if (!dm_path_inside(dm_root(), dest)) {
		fprintf(stderr, "gen-synthetic: %s resolves outside ROOT\n", dest);
		return 1;
	}
	int made = 0;
	for (int i = 0; i < n; i++) {
		uint64_t s = seed + (uint64_t) i;
		dm_buf wasm = {0}, tsv = {0};
		dm_gen_truth truth;
		if (dm_gen_module(s, &wasm, &truth, &e) != DM_OK) {
			fprintf(stderr, "gen-synthetic: seed %llu: %s\n", (unsigned long long) s, e.msg);
			dm_buf_free(&wasm);
			return 1;
		}
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/gen-%llu.wasm", dest, (unsigned long long) s);
		int rc = dm_write_file(p, wasm.p, wasm.n, &e);
		if (rc == DM_OK && dm_gen_truth_tsv(s, &truth, &tsv) == DM_OK) {
			snprintf(p, sizeof p, "%s/gen-%llu.tsv", truth_dir, (unsigned long long) s);
			rc = dm_write_file(p, tsv.p, tsv.n, &e);
		}
		dm_buf_free(&wasm);
		dm_buf_free(&tsv);
		if (rc) {
			fprintf(stderr, "gen-synthetic: %s\n", e.msg);
			return 1;
		}
		made++;
	}
	dm_db* db = open_db();
	if (!db) return 1;
	dm_source src;
	memset(&src, 0, sizeof src);
	snprintf(src.id, sizeof src.id, "synthetic-%s", label);
	snprintf(src.kind, sizeof src.kind, "local");
	snprintf(src.domain, sizeof src.domain, "synthetic");
	snprintf(src.license, sizeof src.license, "generated");
	src.tier = 1;
	src.expect = made;
	dm_kv kv = {"path", dest};
	src.kv = &kv;
	src.nkv = 1;
	int added = 0, changed = 0, same = 0;
	dm_ctl_add_source(
		db, &src, 536870912, "", dm_ctl_i64(db, "run", 0), "", &added, &changed, &same
	);
	printf(
		"generated %d modules (seeds %llu..%llu) into %s as source %s (domain synthetic); truth in "
		"%s\n",
		made, (unsigned long long) seed, (unsigned long long) (seed + (uint64_t) n - 1), dest,
		src.id, truth_dir
	);
	dm_db_close(db);
	return 0;
}

// #endregion

// #region import-snapshots

typedef struct {
	char name[256];
	int mem; // raw image, else coredump
	int aux; // a ledger or a per-snapshot manifest: copied beside the snapshots, never imported
} snapfile;

static int by_name(const void* a, const void* b) {
	return strcmp(((const snapfile*) a)->name, ((const snapfile*) b)->name);
}

static int64_t module_binary(
	dm_db* db, const char* label, const char* module_path, int64_t src_item, dm_error* err
) {
	char sha[65];
	dm_buf m = {0};
	if (module_path) {
		if (dm_read_file(module_path, &m, 512u << 20, err)) return -1;
		if (m.n < 8 || memcmp(m.p, "\0asm\1\0\0\0", 8) != 0) {
			dm_err_set(err, DM_EINVAL, "%s is not a WebAssembly module", module_path);
			dm_buf_free(&m);
			return -1;
		}
		dm_sha256_hex(m.p, m.n, sha);
	}
	else {
		char marker[96];
		snprintf(marker, sizeof marker, "import-snapshots:%s", label);
		dm_sha256_hex(marker, strlen(marker), sha);
	}
	int64_t bid = dm_db_i64(db, 0, "SELECT id FROM binaries WHERE sha256=?", "s", sha);
	if (bid) {
		dm_buf_free(&m);
		return bid;
	}
	char path[PATH_MAX], dir[PATH_MAX];
	path[0] = 0;
	if (module_path) {
		dm_bin_path(path, sizeof path, sha);
		snprintf(dir, sizeof dir, "%s/bin/%.2s", dm_spool_root(), sha);
		if (dm_mkdir_p(dir, err) || dm_write_file(path, m.p, m.n, err)) {
			dm_buf_free(&m);
			return -1;
		}
	}
	dm_db_run(
		db,
		"INSERT OR IGNORE INTO binaries(sha256, size, first_item, domain, path, validation, split, "
		"stage, status,"
		" runnable, parse_ok) VALUES(?,?,?,?,?,1,?,?,?,0,?)",
		"sllssi"
		"ssi",
		sha, (int64_t) m.n, src_item, "mixed", path, dm_split_of_sha(sha), "static",
		module_path ? "pending" : "done", module_path ? 1 : 0
	);
	bid = dm_db_i64(db, 0, "SELECT id FROM binaries WHERE sha256=?", "s", sha);
	if (bid && module_path) {
		dm_spool_register(db, path, "binary", bid, NULL);
		dm_db_run(
			db, "INSERT OR IGNORE INTO binary_sources(binary, item) VALUES(?,?)", "ll", bid,
			src_item
		);
		dm_job_enqueue(db, "static", bid);
	}
	dm_buf_free(&m);
	if (!bid) dm_err_set(err, DM_EIO, "cannot record the module");
	return bid ? bid : -1;
}

static int has_suffix(const char* s, const char* suf) {
	size_t n = strlen(s), k = strlen(suf);
	return n >= k && strcmp(s + n - k, suf) == 0;
}

static int has_flag(int argc, char** argv, const char* flag) {
	for (int i = 0; i < argc; i++)
		if (strcmp(argv[i], flag) == 0) return 1;
	return 0;
}

#define IMPORT_REQ "import:req:"

// the request waits in the control table under its label; the daemon's import thread runs it
static int import_queue(const char* label, const char* real, const char* module, int train) {
	if (strpbrk(real, "\t\n") || (module && strpbrk(module, "\t\n"))) {
		fprintf(stderr, "import-snapshots: a path with a tab or a newline cannot be queued\n");
		return 1;
	}
	char key[128], val[PATH_MAX * 2 + 2];
	snprintf(key, sizeof key, IMPORT_REQ "%s", label);
	snprintf(val, sizeof val, "%s\t%s\t%s", real, module ? module : "", train ? "train" : "");
	dm_db* db = open_db();
	if (!db) return 1;
	int rc = dm_ctl_put(db, key, val);
	dm_db_close(db);
	if (rc) {
		fprintf(stderr, "import-snapshots: could not queue the request\n");
		return 1;
	}
	printf(
		"import-snapshots queued for the daemon (label %s); progress in logs/engine.log\n", label
	);
	return 0;
}

static int import_run(
	dm_db* db, const char* real, const char* label, const char* module, int train, char* msg,
	size_t msgn
);

static int group_of(const char* g) {
	return !g ? 0 : !strcmp(g, "train") ? 1 : !strcmp(g, "validation") ? 0 : -1;
}

// derived import-snapshots <dir> --label L [--module <wasm>] [--group train|validation] [--here]
int dm_import_snapshots_main(int argc, char** argv) {
	const char* label = flag_val(argc, argv, "--label");
	const char* module = flag_val(argc, argv, "--module");
	int train = group_of(flag_val(argc, argv, "--group"));
	if (argc < 2 || argv[1][0] == '-' || !label || train < 0) {
		fprintf(
			stderr, "usage: import-snapshots <dir> --label L [--module <wasm>]"
					" [--group train|validation] [--here]\n"
		);
		return 1;
	}
	if (!label_ok(label)) {
		fprintf(
			stderr, "import-snapshots: the label must be [A-Za-z0-9._-], at most 48 characters\n"
		);
		return 1;
	}
	char real[PATH_MAX];
	struct stat sb;
	if (!realpath(argv[1], real) || stat(real, &sb) != 0 || !S_ISDIR(sb.st_mode)) {
		fprintf(stderr, "%s: not a directory\n", argv[1]);
		return 1;
	}
	char mreal[PATH_MAX];
	if (module && !realpath(module, mreal)) {
		fprintf(stderr, "%s: cannot read the module\n", module);
		return 1;
	}

	if (!has_flag(argc, argv, "--here") && dm_daemon_alive(NULL))
		return import_queue(label, real, module ? mreal : NULL, train);
	dm_db* db = open_db();
	if (!db) return 1;
	char msg[1024] = "";
	int rc = import_run(db, real, label, module ? mreal : NULL, train, msg, sizeof msg);
	dm_db_close(db);
	if (msg[0]) printf("%s\n", msg);
	return rc;
}

// the import on an open db; the in-process command and the daemon's import thread both come here
static int import_run(
	dm_db* db, const char* real, const char* label, const char* module, int train, char* msg,
	size_t msgn
) {
	snapfile* files = calloc(4096, sizeof *files);
	if (!files) return 1;
	int nfiles = 0, skipped = 0, naux = 0;
	DIR* d = opendir(real);
	if (!d) {
		free(files);
		return 1;
	}
	struct dirent* de;
	while ((de = readdir(d)) != NULL && nfiles < 4096) {
		if (de->d_name[0] == '.' || strlen(de->d_name) > 200) continue;
		char from[PATH_MAX];
		snprintf(from, sizeof from, "%s/%s", real, de->d_name);
		struct stat st;
		if (lstat(from, &st) != 0 || !S_ISREG(st.st_mode)) {
			skipped++;
			continue;
		}
		// a peak copy is a spare copy of a snapshot's memory, not a point in the chain
		if (has_suffix(de->d_name, ".peak.mem")) {
			skipped++;
			continue;
		}
		int aux = has_suffix(de->d_name, ".ledger.bin") || has_suffix(de->d_name, ".manifest.json");
		size_t l = strlen(de->d_name);
		int mem = l > 4 && strcmp(de->d_name + l - 4, ".mem") == 0;
		int core = 0;
		if (!mem && !aux) {
			FILE* f = fopen(from, "rb");
			uint8_t h[8] = {0};
			if (f) {
				core = fread(h, 1, 8, f) == 8 && memcmp(h, "\0asm\1\0\0\0", 8) == 0;
				fclose(f);
			}
		}
		if (!mem && !core && !aux) {
			skipped++;
			continue;
		}
		snprintf(files[nfiles].name, sizeof files[nfiles].name, "%s", de->d_name);
		files[nfiles].mem = mem;
		files[nfiles].aux = aux;
		nfiles++;
		naux += aux;
	}
	closedir(d);
	qsort(files, (size_t) nfiles, sizeof *files, by_name);
	if (nfiles == naux) {
		fprintf(stderr, "import-snapshots: no coredump or .mem file in %s\n", real);
		free(files);
		return 1;
	}

	char dest[PATH_MAX];
	dm_error e;
	snprintf(dest, sizeof dest, "%s/keep/import/snapshots/%s", dm_root(), label);
	if (dm_mkdir_p(dest, &e) || !dm_path_inside(dm_root(), dest)) {
		fprintf(stderr, "import-snapshots: %s is not inside ROOT\n", dest);
		free(files);
		return 1;
	}
	dm_alloc_hint mh;
	int mp = dm_manifest_load(real, &mh, &e);
	if (mp < 0) {
		fprintf(stderr, "import-snapshots: %s\n", e.msg);
		free(files);
		return 1;
	}
	if (mp == 1) {
		char mf[PATH_MAX], mt[PATH_MAX];
		snprintf(mf, sizeof mf, "%s/manifest.json", real);
		snprintf(mt, sizeof mt, "%s/manifest.json", dest);
		dm_buf mb = {0};
		if (dm_read_file(mf, &mb, 1u << 20, &e) != DM_OK ||
			dm_write_file(mt, mb.p, mb.n, &e) != DM_OK) {
			fprintf(stderr, "import-snapshots: %s\n", e.msg);
			dm_buf_free(&mb);
			free(files);
			return 1;
		}
		dm_buf_free(&mb);
	}

	// the source and item rows that hold the module's provenance; the source is already done
	char sid[100], url[200];
	snprintf(sid, sizeof sid, "snapshots-%s", label);
	snprintf(url, sizeof url, "import-snapshots://%s", label);
	dm_source src;
	memset(&src, 0, sizeof src);
	snprintf(src.id, sizeof src.id, "%s", sid);
	snprintf(src.kind, sizeof src.kind, "local");
	snprintf(src.domain, sizeof src.domain, "mixed");
	src.tier = 1;
	src.expect = nfiles - naux;
	dm_kv kv = {"path", dest};
	src.kv = &kv;
	src.nkv = 1;
	int added = 0, changed = 0, same = 0;
	dm_ctl_add_source(
		db, &src, 536870912, "", dm_ctl_i64(db, "run", 0), "validation", &added, &changed, &same
	);
	dm_db_run(db, "UPDATE sources SET status='done' WHERE id=?", "s", sid);
	dm_db_run(
		db,
		"INSERT OR IGNORE INTO items(source, url, expect_size, hint, status) "
		"VALUES(?,?,-1,'wasm','done')",
		"ss", sid, url
	);
	int64_t item = dm_db_i64(db, 0, "SELECT id FROM items WHERE url=?", "s", url);
	int64_t bid = module_binary(db, label, module, item, &e);
	if (bid < 0) {
		fprintf(stderr, "import-snapshots: %s\n", e.msg);
		free(files);
		return 1;
	}

	int imported = 0, cores = 0, mems = 0, bad = 0, known = 0;
	int64_t prev = 0;
	for (int i = 0; i < nfiles; i++) {
		char from[PATH_MAX], to[PATH_MAX];
		snprintf(from, sizeof from, "%s/%s", real, files[i].name);
		snprintf(to, sizeof to, "%s/%s", dest, files[i].name);
		dm_buf b = {0};
		if (dm_read_file(from, &b, SNAP_MAX, &e) != DM_OK ||
			dm_write_file(to, b.p, b.n, &e) != DM_OK) {
			fprintf(stderr, "skipping %s: %s\n", files[i].name, e.msg);
			dm_buf_free(&b);
			bad++;
			continue;
		}
		dm_buf_free(&b);
		if (!dm_path_inside(dm_root(), to)) {
			fprintf(stderr, "refusing %s: the copy is outside ROOT\n", to);
			bad++;
			continue;
		}
		if (files[i].aux) continue;
		dm_mem m;
		int lr = dm_snapshot_load(to, &m, &e);
		if (lr == DM_OK)
			dm_mem_free(&m);
		else if (lr != DM_ENOTSUP) {
			fprintf(stderr, "skipping %s: %s\n", files[i].name, e.msg);
			bad++;
			continue;
		}
		int64_t id = dm_db_i64(db, 0, "SELECT id FROM snapshots WHERE path=?", "s", to);
		if (id)
			known++;
		else {
			dm_db_run(
				db,
				"INSERT INTO snapshots(binary, run_dyn, ladder, fuel, mem_limit, parent, path, "
				"status, validation)"
				" VALUES(?,0,?,0,0,?,?,'pending',?)",
				"lilsi", bid, train ? DM_LADDER_CAPTURE : 3, prev, to, !train
			);
			id = dm_db_last_id(db);
			dm_job_enqueue(db, "price", id);
			imported++;
		}
		prev = id;
		if (files[i].mem)
			mems++;
		else
			cores++;
	}
	dm_q_update_binary(db, bid);
	snprintf(
		msg, msgn,
		"imported %d snapshots (%d coredumps, %d raw images) from %s into %s as a parent chain on "
		"binary %lld "
		"(%s); %d already known, %d skipped as unreadable, %d not snapshots; rows go to keep/%s",
		imported, cores, mems, real, dest, (long long) bid,
		module ? "module attached"
			   : "no module, "
				 "instantiate image treated as zero",
		known, bad, skipped, train ? "rows-capture" : "rows-validation"
	);
	free(files);
	return bad && !imported && !known ? 1 : 0;
}

// runs the queued requests in key order, one at a time; each is cleared once its import has
// finished
int dm_import_pending(dm_db* db) {
	int ran = 0;
	char key[128], val[PATH_MAX * 2 + 2];
	const char* next = "SELECT k FROM control WHERE k LIKE 'import:req:%' ORDER BY k LIMIT 1";
	while (dm_db_str(db, key, sizeof key, next, "") == 0) {
		if (dm_ctl_get(db, key, val, sizeof val)) {
			dm_ctl_del(db, key);
			continue;
		}
		char* tab = strchr(val, '\t');
		if (tab) *tab++ = 0;
		char* grp = tab ? strchr(tab, '\t') : NULL;
		if (grp) *grp++ = 0;
		const char* module = tab && *tab ? tab : NULL;
		char msg[1024] = "";
		int train = group_of(grp && *grp ? grp : NULL) == 1;
		int rc = import_run(db, val, key + strlen(IMPORT_REQ), module, train, msg, sizeof msg);
		dm_ctl_del(db, key);
		dm_log(rc ? DM_LOG_WARN : DM_LOG_INFO, "%s (%s)", msg[0] ? msg : "import failed", key);
		ran++;
	}
	return ran;
}

// #endregion

// #region retag

#define RETAG_REQ "retag:req:"

typedef struct idlist {
	int64_t* v;
	size_t n, cap;
} idlist;

static int id_cb(void* u, sqlite3_stmt* st) {
	idlist* l = u;
	if (l->n == l->cap) {
		size_t c = l->cap ? l->cap * 2 : 256;
		int64_t* v = realloc(l->v, c * sizeof *v);
		if (!v) return 1;
		l->v = v, l->cap = c;
	}
	l->v[l->n++] = sqlite3_column_int64(st, 0);
	return 0;
}

// keep/<sub>/<id>.bin goes to keep/retagged/<sub>/ so the old group's views stop reading it;
// 1 moved, 0 absent, -1 failed
static int move_aside(const char* sub, int64_t id) {
	char from[PATH_MAX], dir[PATH_MAX], to[PATH_MAX + 32];
	snprintf(from, sizeof from, "%s/keep/%s/%lld.bin", dm_root(), sub, (long long) id);
	if (access(from, F_OK) != 0) return 0;
	snprintf(dir, sizeof dir, "%s/keep/retagged/%s", dm_root(), sub);
	snprintf(to, sizeof to, "%s/%lld.bin", dir, (long long) id);
	return dm_mkdir_p(dir, NULL) == DM_OK && rename(from, to) == 0 ? 1 : -1;
}

// moves imported snapshots between the validation group (ladder 3) and the training captures
// (ladder 6): the chains under a label, a label prefix ending in '*', or the snapshot paths listed
// one per line in `list`. Price runs again so rows and samples land in the new group, and its
// finish queues m13 again; a move to validation also drops the snapshots' pool samples
static int retag_run(
	dm_db* db, const char* pat, const char* list, int train, char* msg, size_t msgn
) {
	int from = train ? 3 : DM_LADDER_CAPTURE, to = train ? DM_LADDER_CAPTURE : 3;
	idlist ids = {0};
	if (list) {
		FILE* f = fopen(list, "r");
		if (!f) {
			snprintf(msg, msgn, "retag %s: cannot read %s", pat, list);
			return 1;
		}
		char line[PATH_MAX];
		while (fgets(line, sizeof line, f)) {
			line[strcspn(line, "\r\n")] = 0;
			if (line[0])
				dm_db_each(
					db, "SELECT id FROM snapshots WHERE path=? AND ladder=?", "si", id_cb, &ids,
					line, from
				);
		}
		fclose(f);
	}
	else {
		size_t n = strlen(pat);
		int glob = n && pat[n - 1] == '*';
		char pre[PATH_MAX];
		snprintf(
			pre, sizeof pre, "%s/keep/import/snapshots/%.*s%s", dm_root(), (int) (glob ? n - 1 : n),
			pat, glob ? "" : "/"
		);
		dm_db_each(
			db,
			"SELECT id FROM snapshots WHERE substr(path, 1, length(?1))=?1 AND ladder=?2 ORDER BY "
			"id",
			"si", id_cb, &ids, pre, from
		);
	}
	if (dm_db_begin(db)) {
		free(ids.v);
		snprintf(msg, msgn, "retag %s: the database is busy", pat);
		return 1;
	}
	for (size_t i = 0; i < ids.n; i++) {
		int64_t id = ids.v[i];
		dm_db_run(
			db, "UPDATE snapshots SET ladder=?, validation=? WHERE id=?", "iil", to, !train, id
		);
		dm_db_run(
			db,
			"UPDATE jobs SET status='pending', attempts=0, next_try=0, error=NULL,"
			" lease_owner=NULL WHERE stage='price' AND ref=?"
			" AND status IN ('done','failed','discarded')",
			"l", id
		);
		dm_db_run(
			db,
			"DELETE FROM jobs WHERE stage='m13' AND ref=? AND status='pending'"
			" AND lease_owner IS NULL",
			"l", id
		);
	}
	if (dm_db_commit(db)) {
		dm_db_rollback(db);
		free(ids.v);
		snprintf(msg, msgn, "retag %s: the commit failed", pat);
		return 1;
	}
	const char* fsub = train ? "rows-validation" : "rows-capture";
	char msub[64];
	snprintf(msub, sizeof msub, "m13/%s", fsub);
	int moved = 0, bad = 0;
	for (size_t i = 0; i < ids.n; i++) {
		int a = move_aside(fsub, ids.v[i]), b = move_aside(msub, ids.v[i]);
		moved += (a > 0) + (b > 0);
		bad += (a < 0) + (b < 0);
	}
	int64_t dropped = 0;
	if (!train && dm_sample_drop(db, ids.v, ids.n, &dropped) != DM_OK) bad++;
	snprintf(
		msg, msgn,
		"retag %s: %zu snapshots to the %s group (ladder %d), price queued again; "
		"%d old rows files moved to keep/retagged/, %lld pool samples dropped, %d failures",
		pat, ids.n, train ? "train" : "validation", to, moved, (long long) dropped, bad
	);
	dm_db_event(db, bad ? "warn" : "info", "%s", msg);
	free(ids.v);
	return bad ? 1 : 0;
}

// derived retag-snapshots <label|prefix*> | --list <file> --group train|validation [--here]
int dm_retag_snapshots_main(int argc, char** argv) {
	const char* group = flag_val(argc, argv, "--group");
	const char* listarg = flag_val(argc, argv, "--list");
	int train = group ? group_of(group) : -1;
	char lab[64] = "", list[PATH_MAX] = "";
	if (listarg) {
		const char* b = strrchr(listarg, '/');
		snprintf(lab, sizeof lab, "list-%.40s", b ? b + 1 : listarg);
		for (char* c = lab; *c; c++)
			if (!isalnum((unsigned char) *c) && *c != '.' && *c != '-' && *c != '_') *c = '_';
		if (!realpath(listarg, list)) list[0] = 0;
	}
	else if (argc >= 2 && argv[1][0] != '-') {
		size_t n = strlen(argv[1]);
		snprintf(lab, sizeof lab, "%.*s", (int) (n && argv[1][n - 1] == '*' ? n - 1 : n), argv[1]);
	}
	if (train < 0 || !label_ok(lab) || (listarg && !list[0])) {
		fprintf(
			stderr,
			"usage: retag-snapshots <label|prefix*> | --list <file> --group train|validation"
			" [--here]\n"
		);
		return 1;
	}
	const char* pat = listarg ? lab : argv[1];
	dm_db* db = open_db();
	if (!db) return 1;
	int rc;
	if (!has_flag(argc, argv, "--here") && dm_daemon_alive(NULL)) {
		char key[128], val[PATH_MAX + 32];
		snprintf(key, sizeof key, RETAG_REQ "%s", pat);
		snprintf(val, sizeof val, "%s%s%s", group, list[0] ? "\t" : "", list);
		rc = dm_ctl_put(db, key, val) ? 1 : 0;
		if (rc)
			fprintf(stderr, "retag-snapshots: could not queue the request\n");
		else
			printf(
				"retag-snapshots queued for the daemon (%s to %s); progress in "
				"logs/engine.log\n",
				pat, group
			);
	}
	else {
		char msg[1024] = "";
		rc = retag_run(db, pat, list[0] ? list : NULL, train, msg, sizeof msg);
		printf("%s\n", msg);
	}
	dm_db_close(db);
	return rc;
}

// runs the queued retag requests in key order; each is cleared once it has run
int dm_retag_pending(dm_db* db) {
	int ran = 0;
	char key[128], val[PATH_MAX + 32];
	const char* next = "SELECT k FROM control WHERE k LIKE 'retag:req:%' ORDER BY k LIMIT 1";
	while (dm_db_str(db, key, sizeof key, next, "") == 0) {
		int train = -1;
		char* list = NULL;
		if (dm_ctl_get(db, key, val, sizeof val) == 0) {
			list = strchr(val, '\t');
			if (list) *list++ = 0;
			train = group_of(val);
		}
		char msg[1024] = "";
		int rc =
			train < 0 ? 1 : retag_run(db, key + strlen(RETAG_REQ), list, train, msg, sizeof msg);
		dm_ctl_del(db, key);
		dm_log(rc ? DM_LOG_WARN : DM_LOG_INFO, "%s (%s)", msg[0] ? msg : "retag failed", key);
		ran++;
	}
	return ran;
}

// #endregion
