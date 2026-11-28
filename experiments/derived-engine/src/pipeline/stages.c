#include "../../vendor/zstd/lib/zstd.h"
#include "adapt.h"
#include "instr.h"
#include "log.h"
#include "m13.h"
#include "safeio.h"
#include "shard.h"
#include "stage.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// #region helpers

void dm_bin_path(char* out, size_t n, const char* sha) {
	snprintf(out, n, "%s/bin/%.2s/%s.wasm", dm_spool_root(), sha, sha);
}

static char* dup_text(sqlite3_stmt* st, int col) {
	const char* t = (const char*) sqlite3_column_text(st, col);
	return t ? strdup(t) : NULL;
}

typedef struct {
	char* s;
} onetext;

static int onetext_cb(void* u, sqlite3_stmt* st) {
	((onetext*) u)->s = dup_text(st, 0);
	return 1;
}

// malloc'd text of the first column of the first row, or NULL
static char* db_text(dm_db* db, const char* sql, int64_t arg) {
	onetext o = {NULL};
	dm_db_each(db, sql, "l", onetext_cb, &o, arg);
	return o.s;
}

static int claim_jobs(dm_db* db, const char* stage, const char* extra, dm_job* j) {
	char ex[900];
	snprintf(ex, sizeof ex, "stage='%s'%s%s", stage, extra ? " AND " : "", extra ? extra : "");
	int rc = dm_lease_claim(db, "jobs", "pending", ex, j->owner, DM_LEASE_TTL, &j->id);
	if (rc == 1) j->ref = dm_db_i64(db, 0, "SELECT ref FROM jobs WHERE id=?", "l", j->id);
	return rc;
}

static int run_dir(char* out, size_t n, const char* sub, int run, int64_t a, const char* name) {
	snprintf(out, n, "%s/%s/%d/%lld-%s", dm_spool_root(), sub, run, (long long) a, name);
	return dm_mkdir_p(out, NULL);
}

static int rm_entry(const char* p, const struct stat* sb, int flag, struct FTW* ftw) {
	(void) sb, (void) flag, (void) ftw;
	remove(p);
	return 0;
}

// a directory the engine made for itself, depth first; symlinks are removed, never followed
static void rm_tree(const char* dir) {
	nftw(dir, rm_entry, 16, FTW_DEPTH | FTW_PHYS);
}

// #endregion

// #region sources as JSON

char* dm_source_to_json(const dm_source* s, int64_t max_bytes) {
	cJSON* o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "id", s->id);
	cJSON_AddStringToObject(o, "kind", s->kind);
	cJSON_AddStringToObject(o, "domain", s->domain);
	cJSON_AddNumberToObject(o, "tier", s->tier);
	cJSON_AddNumberToObject(o, "expect", (double) s->expect);
	cJSON_AddStringToObject(o, "license", s->license);
	cJSON_AddStringToObject(o, "lineage", s->lineage);
	cJSON_AddStringToObject(o, "base_dir", s->base_dir);
	cJSON_AddNumberToObject(o, "max_bytes", (double) max_bytes);
	cJSON* kv = cJSON_AddObjectToObject(o, "kv");
	for (size_t i = 0; i < s->nkv; i++) cJSON_AddStringToObject(kv, s->kv[i].key, s->kv[i].val);
	char* out = cJSON_PrintUnformatted(o);
	cJSON_Delete(o);
	return out;
}

static void copy_str(char* dst, size_t n, const cJSON* o, const char* key) {
	cJSON* v = cJSON_GetObjectItemCaseSensitive((cJSON*) o, key);
	snprintf(dst, n, "%s", cJSON_IsString(v) ? v->valuestring : "");
}

int dm_source_load(const char* json, dm_source_h* h, int64_t* max_bytes) {
	memset(h, 0, sizeof *h);
	h->root = cJSON_Parse(json);
	if (!h->root) return DM_EINVAL;
	dm_source* s = &h->src;
	copy_str(s->id, sizeof s->id, h->root, "id");
	copy_str(s->kind, sizeof s->kind, h->root, "kind");
	copy_str(s->domain, sizeof s->domain, h->root, "domain");
	copy_str(s->license, sizeof s->license, h->root, "license");
	copy_str(s->lineage, sizeof s->lineage, h->root, "lineage");
	copy_str(s->base_dir, sizeof s->base_dir, h->root, "base_dir");
	cJSON* v = cJSON_GetObjectItemCaseSensitive(h->root, "tier");
	s->tier = cJSON_IsNumber(v) ? (int) v->valuedouble : 1;
	v = cJSON_GetObjectItemCaseSensitive(h->root, "expect");
	s->expect = cJSON_IsNumber(v) ? (int64_t) v->valuedouble : 0;
	v = cJSON_GetObjectItemCaseSensitive(h->root, "max_bytes");
	if (max_bytes) *max_bytes = cJSON_IsNumber(v) ? (int64_t) v->valuedouble : 536870912;
	cJSON* kv = cJSON_GetObjectItemCaseSensitive(h->root, "kv");
	int n = cJSON_IsObject(kv) ? cJSON_GetArraySize(kv) : 0;
	h->kv = calloc((size_t) n + 1, sizeof *h->kv);
	if (!h->kv) return DM_ENOMEM;
	int i = 0;
	cJSON* c;
	cJSON_ArrayForEach(c, kv) {
		if (!cJSON_IsString(c)) continue;
		h->kv[i].key = c->string;
		h->kv[i].val = c->valuestring;
		i++;
	}
	s->nkv = (size_t) i;
	s->kv = h->kv;
	return DM_OK;
}

void dm_source_h_free(dm_source_h* h) {
	cJSON_Delete(h->root);
	free(h->kv);
	memset(h, 0, sizeof *h);
}

// #endregion

// #region binaries

// #region restore traffic

// ranged R2 reads that put reaped data back (binaries, coredumps) are the engine's own traffic: the
// governor counts them as such, they run at half of net_rate, and a read over 100 MB waits for and
// holds the box-wide net lock like a large fetch. Untracked, a backfill of 500 MB coredumps looked
// like other traffic, tripped the net governor and held fetch (2026-11-26)
#define RESTORE_BIG (100u << 20)
static _Atomic int g_restoring, g_restore_lock;
static _Atomic int64_t g_restore_rate = 2 << 20;

void dm_restore_set_rate(int64_t net_rate) {
	g_restore_rate = net_rate > 1 ? net_rate / 2 : 0;
}

int dm_restore_active(void) {
	return g_restoring;
}

int dm_restore_lock_held(void) {
	return g_restore_lock;
}

static int r2_range_own(const char* key, uint64_t off, uint64_t len, dm_buf* out, dm_error* err) {
	dm_r2 r2;
	int rc = dm_r2_init(&r2, err);
	if (rc) return rc;
	static pthread_mutex_t big_mu = PTHREAD_MUTEX_INITIALIZER;
	int big = len > RESTORE_BIG;
	if (big) {
		// one large restore at a time in the engine, then the box-wide lock (up to 30 minutes)
		pthread_mutex_lock(&big_mu);
		int got = 0;
		for (int t = 0; t < 360 && !got && !dm_stop_flag; t++) {
			got = mkdir(dm_net_lock_path(), 0700) == 0;
			if (!got) sleep(5);
		}
		if (!got) {
			pthread_mutex_unlock(&big_mu);
			return dm_err_set(
				err, DM_ESUB, "net lock held by another project; restore of %s waits", key
			);
		}
		g_restore_lock = 1;
	}
	g_restoring++;
	rc = dm_r2_get_range_rate(&r2, key, off, len, g_restore_rate, out, err);
	g_restoring--;
	if (big) {
		g_restore_lock = 0;
		rmdir(dm_net_lock_path());
		pthread_mutex_unlock(&big_mu);
	}
	return rc;
}

// #endregion

int dm_binary_load(dm_db* db, int64_t id, dm_buf* out, dm_error* err) {
	char sha[65];
	if (dm_db_str(db, sha, sizeof sha, "SELECT sha256 FROM binaries WHERE id=?", "l", id))
		return dm_err_set(err, DM_EINVAL, "binary %lld not found", (long long) id);
	char path[PATH_MAX];
	dm_bin_path(path, sizeof path, sha);
	size_t start = out->n;
	if (dm_read_file(path, out, 0, NULL) != DM_OK) {
		out->n = start;
		char* key = db_text(
			db,
			"SELECT s.r2_key FROM binaries b JOIN shards s ON s.id=b.pack"
			" WHERE b.id=? AND s.status='uploaded'",
			id
		);
		int64_t off = dm_db_i64(db, -1, "SELECT pack_off FROM binaries WHERE id=?", "l", id);
		int64_t clen = dm_db_i64(db, -1, "SELECT pack_clen FROM binaries WHERE id=?", "l", id);
		if (!key || off < 0 || clen <= 0) {
			free(key);
			return dm_err_set(
				err, DM_EIO, "binary %s is gone from the spool and not in an uploaded pack", sha
			);
		}
		dm_buf frame = {0};
		int rc = r2_range_own(key, (uint64_t) off, (uint64_t) clen, &frame, err);
		free(key);
		if (rc != DM_OK) {
			dm_buf_free(&frame);
			return rc;
		}
		unsigned long long n = ZSTD_getFrameContentSize(frame.p, frame.n);
		if (n == ZSTD_CONTENTSIZE_ERROR || n == ZSTD_CONTENTSIZE_UNKNOWN || n > (1ULL << 30)) {
			dm_buf_free(&frame);
			return dm_err_set(err, DM_EINVAL, "pack frame of %s has no usable size", sha);
		}
		uint8_t* tmp = malloc(n ? n : 1);
		size_t got = tmp ? ZSTD_decompress(tmp, n, frame.p, frame.n) : 0;
		dm_buf_free(&frame);
		if (!tmp || ZSTD_isError(got) || got != n) {
			free(tmp);
			return dm_err_set(err, DM_EIO, "cannot decompress the pack frame of %s", sha);
		}
		rc = dm_buf_put(out, tmp, got);
		free(tmp);
		if (rc) return dm_err_set(err, DM_ENOMEM, "out of memory");
	}
	char check[65];
	dm_sha256_hex(out->p + start, out->n - start, check);
	if (strcmp(check, sha) != 0) {
		out->n = start;
		return dm_err_set(err, DM_EIO, "sha256 of %s does not match its bytes", sha);
	}
	return DM_OK;
}

// restores the canonical spool copy when it is gone, and registers it again
static int ensure_binary_file(dm_db* db, int64_t id, char* path, size_t n, dm_error* err) {
	char sha[65];
	if (dm_db_str(db, sha, sizeof sha, "SELECT sha256 FROM binaries WHERE id=?", "l", id))
		return dm_err_set(err, DM_EINVAL, "binary %lld not found", (long long) id);
	dm_bin_path(path, n, sha);
	if (access(path, R_OK) == 0) return DM_OK;
	dm_buf b = {0};
	int rc = dm_binary_load(db, id, &b, err);
	if (rc == DM_OK) {
		char dir[PATH_MAX];
		snprintf(dir, sizeof dir, "%s/bin/%.2s", dm_spool_root(), sha);
		rc = dm_mkdir_p(dir, err);
		if (rc == DM_OK) rc = dm_write_file(path, b.p, b.n, err);
		if (rc == DM_OK) rc = dm_spool_register(db, path, "binary", id, err);
	}
	dm_buf_free(&b);
	return rc;
}

// #endregion

// #region snapshot restore

// bytes [off, off+len) of a pack: the spool copy while it is there, else a ranged GET from R2
// (len 0: the whole object)
static int pack_bytes(
	const char* local, const char* key, uint64_t off, uint64_t len, dm_buf* out, dm_error* err
) {
	int fd = local && *local ? open(local, O_RDONLY | O_CLOEXEC) : -1;
	if (fd >= 0) {
		struct stat st;
		int rc = fstat(fd, &st) == 0 ? DM_OK : DM_EIO;
		if (!len && rc == DM_OK) len = (uint64_t) st.st_size - off;
		if (rc == DM_OK && off + len > (uint64_t) st.st_size) rc = DM_EIO;
		if (rc == DM_OK) {
			uint8_t* p = malloc(len ? len : 1);
			if (!p || pread(fd, p, len, (off_t) off) != (ssize_t) len)
				rc = DM_EIO;
			else
				rc = dm_buf_put(out, p, len);
			free(p);
		}
		close(fd);
		if (rc == DM_OK) return DM_OK;
		out->n = 0;
	}
	if (!len) {
		dm_r2 r2;
		int rc = dm_r2_init(&r2, err);
		if (rc) return rc;
		int64_t size = 0;
		char etag[65];
		if ((rc = dm_r2_head(&r2, key, &size, etag, err))) return rc;
		if (size <= 0) return dm_err_set(err, DM_EIO, "R2 object %s is empty", key);
		len = (uint64_t) size;
	}
	return r2_range_own(key, off, len, out, err);
}

// one zstd frame to its content, refused above 1 GiB (the snapshot load limit)
static int unframe(const dm_buf* frame, dm_buf* out, dm_error* err) {
	unsigned long long n = ZSTD_getFrameContentSize(frame->p, frame->n);
	if (n == ZSTD_CONTENTSIZE_ERROR || n == ZSTD_CONTENTSIZE_UNKNOWN || n > (1ULL << 30))
		return dm_err_set(err, DM_EINVAL, "pack frame has no usable size");
	uint8_t* tmp = malloc(n ? n : 1);
	size_t got = tmp ? ZSTD_decompress(tmp, n, frame->p, frame->n) : 0;
	int rc = !tmp || ZSTD_isError(got) || got != n
				 ? dm_err_set(err, DM_EIO, "cannot decompress a pack frame")
				 : dm_buf_put(out, tmp, got);
	free(tmp);
	return rc;
}

// rows packed before db v7 have no frame position: read the pack's index (spool copy or R2) and
// record it for every snapshot in that pack
static int snap_index(dm_db* db, int64_t pack, dm_error* err) {
	char* key = db_text(db, "SELECT r2_key FROM shards WHERE id=? AND status='uploaded'", pack);
	char* idx = db_text(db, "SELECT COALESCE(idx_path,'') FROM shards WHERE id=?", pack);
	if (!key) {
		free(idx);
		return dm_err_set(err, DM_EIO, "pack %lld is not uploaded", (long long) pack);
	}
	char ikey[400];
	size_t kl = strlen(key);
	snprintf(ikey, sizeof ikey, "%.*s.idx.tsv.zst", (int) (kl > 4 ? kl - 4 : kl), key);
	dm_buf z = {0}, t = {0};
	int rc = pack_bytes(idx, ikey, 0, 0, &z, err);
	if (rc == DM_OK) rc = unframe(&z, &t, err);
	if (rc == DM_OK) rc = dm_buf_put(&t, "", 1);
	int n = 0;
	if (rc == DM_OK && dm_db_begin(db) == DM_OK) {
		for (char *save = NULL, *line = strtok_r((char*) t.p, "\n", &save); line;
			 line = strtok_r(NULL, "\n", &save)) {
			long long id, off;
			size_t clen;
			if (sscanf(line, "snap-%lld\t%lld\t%zu\t", &id, &off, &clen) != 3) continue;
			dm_db_run(
				db, "UPDATE snapshots SET pack_off=?, pack_clen=? WHERE id=? AND pack=?", "llll",
				(int64_t) off, (int64_t) clen, (int64_t) id, pack
			);
			n++;
		}
		if (dm_db_commit(db)) {
			dm_db_rollback(db);
			rc = dm_err_set(err, DM_EIO, "cannot record the frames of pack %lld", (long long) pack);
		}
	}
	else if (rc == DM_OK)
		rc = dm_err_set(err, DM_EIO, "db busy recording the frames of pack %lld", (long long) pack);
	if (rc == DM_OK && !n)
		rc = dm_err_set(err, DM_EINVAL, "pack %lld index lists no snapshots", (long long) pack);
	dm_buf_free(&z);
	dm_buf_free(&t);
	free(key);
	free(idx);
	return rc;
}

// puts a reaped coredump back at its spool path from its R2 pack and registers it again; the
// cover pass marks it reapable once no price job needs it
int dm_snapshot_path_ok(const char* path) {
	if (!path || path[0] != '/' || strstr(path, "..")) return 0;
	return access(path, F_OK) != 0 || dm_path_inside(dm_root(), path);
}

int dm_snapshot_restore(dm_db* db, int64_t id, const char* path, dm_error* err) {
	if (access(path, R_OK) == 0) return DM_OK;
	// lexical first: reap removes empty directories, so the parent is often gone; the resolved
	// check runs again once the parent exists, before anything is written
	const char* sr = dm_spool_root();
	size_t sl = strlen(sr);
	if (strncmp(path, sr, sl) != 0 || path[sl] != '/' || strstr(path, ".."))
		return dm_err_set(
			err, DM_EREFUSE, "snapshot %lld is not a spool file: %s", (long long) id, path
		);
	int64_t pack = dm_db_i64(db, 0, "SELECT COALESCE(pack,0) FROM snapshots WHERE id=?", "l", id);
	if (!pack)
		return dm_err_set(
			err, DM_EIO, "snapshot %lld is gone from the spool and was never packed", (long long) id
		);
	int rc = DM_OK;
	if (dm_db_i64(db, -1, "SELECT COALESCE(pack_clen,-1) FROM snapshots WHERE id=?", "l", id) <=
			0 &&
		(rc = snap_index(db, pack, err)))
		return rc;
	int64_t off =
		dm_db_i64(db, -1, "SELECT COALESCE(pack_off,-1) FROM snapshots WHERE id=?", "l", id);
	int64_t clen =
		dm_db_i64(db, -1, "SELECT COALESCE(pack_clen,-1) FROM snapshots WHERE id=?", "l", id);
	char* key = db_text(db, "SELECT r2_key FROM shards WHERE id=?", pack);
	char* local = db_text(db, "SELECT path FROM shards WHERE id=?", pack);
	if (off < 0 || clen <= 0 || !key)
		rc = dm_err_set(
			err, DM_EIO, "snapshot %lld has no frame in pack %lld", (long long) id, (long long) pack
		);
	dm_buf frame = {0}, body = {0};
	if (rc == DM_OK) rc = pack_bytes(local, key, (uint64_t) off, (uint64_t) clen, &frame, err);
	if (rc == DM_OK) rc = unframe(&frame, &body, err);
	if (rc == DM_OK) {
		char dir[PATH_MAX];
		snprintf(dir, sizeof dir, "%s", path);
		char* slash = strrchr(dir, '/');
		if (slash) *slash = '\0';
		rc = dm_mkdir_p(dir, err);
	}
	if (rc == DM_OK && !dm_path_inside(sr, path))
		rc = dm_err_set(
			err, DM_EREFUSE, "snapshot %lld resolves outside the spool: %s", (long long) id, path
		);
	if (rc == DM_OK) rc = dm_write_file(path, body.p, body.n, err);
	if (rc == DM_OK) rc = dm_spool_register(db, path, "snapshot", id, err);
	if (rc == DM_OK)
		dm_log(
			DM_LOG_INFO, "snapshot %lld restored from pack %lld (%zu bytes)", (long long) id,
			(long long) pack, body.n
		);
	dm_buf_free(&frame);
	dm_buf_free(&body);
	free(key);
	free(local);
	return rc;
}

// #endregion

// #region resolve and fetch

// items are buffered and written in short transactions: resolvers make network calls between
// items, and a transaction left open across them held the write lock for minutes (heartbeat and
// every other writer got "database is locked")
#define EMIT_BATCH 500

int dm_emit_flush(dm_emit_ctx* c) {
	if (c->n == 0) return DM_OK;
	c->last = dm_mono();
	if (dm_db_begin(c->db)) return DM_EIO; // busy: the items stay buffered for the next flush
	int64_t added = 0;
	for (int i = 0; i < c->n; i++) {
		const dm_item* it = &c->buf[i];
		dm_db_run(
			c->db,
			"INSERT OR IGNORE INTO items(source, url, expect_size, lineage_key, hint) "
			"VALUES(?,?,?,?,?)",
			"ssl"
			"ss",
			c->source, it->url, it->expect_size, it->lineage_key, it->hint
		);
		added += dm_db_changes(c->db);
	}
	if (dm_db_commit(c->db)) {
		dm_db_rollback(c->db);
		return DM_EIO;
	}
	c->added += added;
	c->n = 0;
	return DM_OK;
}

int dm_emit_item(void* u, const dm_item* it) {
	dm_emit_ctx* c = u;
	if (!c->buf) {
		c->buf = malloc(EMIT_BATCH * sizeof *c->buf);
		if (!c->buf) return DM_ENOMEM;
		c->last = dm_mono();
	}
	if (c->n >= EMIT_BATCH && dm_emit_flush(c)) return DM_EIO; // still busy with a full buffer
	c->buf[c->n++] = *it;
	if (c->n >= EMIT_BATCH || dm_mono() - c->last >= c->flush_s) dm_emit_flush(c);
	return DM_OK;
}

static int run_resolve(dm_sched* s, dm_db* db, dm_job* j, dm_error* err) {
	(void) s;
	char* id = db_text(db, "SELECT id FROM sources WHERE rowid=?", j->id);
	char* spec = db_text(db, "SELECT spec FROM sources WHERE rowid=?", j->id);
	if (!id || !spec) {
		free(id);
		free(spec);
		return dm_err_set(err, DM_EINVAL, "source row %lld has no spec", (long long) j->id);
	}
	dm_source_h h;
	int rc = dm_source_load(spec, &h, NULL);
	free(spec);
	if (rc) {
		dm_err_set(err, DM_EINVAL, "source %s: bad spec", id);
		free(id);
		return DM_EINVAL;
	}
	char cache[PATH_MAX];
	snprintf(cache, sizeof cache, "%s/tmp/resolve", dm_spool_root());
	dm_mkdir_p(cache, NULL);
	dm_emit_ctx c = {.db = db, .source = id, .flush_s = 1.0};
	rc = dm_resolve_source(&h.src, cache, dm_emit_item, &c, err);
	if (dm_emit_flush(&c) && rc == DM_OK)
		rc = dm_err_set(err, DM_EIO, "source %s: item write failed", id);
	free(c.buf);
	if (rc == DM_OK) {
		dm_db_run(
			db,
			"UPDATE sources SET resolved_items=(SELECT count(*) FROM items WHERE source=?1)"
			" WHERE rowid=?2",
			"sl", id, j->id
		);
		dm_log(DM_LOG_INFO, "resolved %s: %lld new items", id, (long long) c.added);
	}
	dm_source_h_free(&h);
	free(id);
	return rc;
}

typedef struct {
	char url[2100], hint[72], source[100];
	int64_t expect, max_bytes;
} itemrow;

static int item_cb(void* u, sqlite3_stmt* st) {
	itemrow* r = u;
	snprintf(r->url, sizeof r->url, "%s", (const char*) sqlite3_column_text(st, 0));
	r->expect = sqlite3_column_int64(st, 1);
	const char* h = (const char*) sqlite3_column_text(st, 2);
	snprintf(r->hint, sizeof r->hint, "%s", h ? h : "");
	const char* so = (const char*) sqlite3_column_text(st, 3);
	snprintf(r->source, sizeof r->source, "%s", so ? so : "");
	r->max_bytes = sqlite3_column_int64(st, 4);
	return 1;
}

static int load_item(dm_db* db, int64_t id, itemrow* r) {
	memset(r, 0, sizeof *r);
	r->expect = -1;
	r->max_bytes = 536870912;
	dm_db_each(
		db,
		"SELECT i.url, COALESCE(i.expect_size,-1), i.hint, i.source,"
		" COALESCE((SELECT max_bytes FROM sources WHERE id=i.source), 536870912)"
		" FROM items i WHERE i.id=?",
		"l", item_cb, r, id
	);
	return r->url[0] ? 0 : -1;
}

#define BIG_FETCH (100LL << 20)
static int big_in_flight;

static int run_fetch(dm_sched* s, dm_db* db, dm_job* j, dm_error* err) {
	itemrow r;
	if (load_item(db, j->id, &r))
		return dm_err_set(err, DM_EINVAL, "item %lld not found", (long long) j->id);
	const dm_cfg* cfg = dm_sched_cfg(s);
	int64_t size = r.expect;
	if (size < 0) {
		int64_t hs = -1;
		if (dm_head_size(r.url, &hs, NULL) == DM_OK) size = hs;
	}
	int big = size > BIG_FETCH;
	if (big) {
		if (dm_sched_gov_mask(s) & DM_PAUSE_BIGFETCH) {
			j->release_s = 60;
			return DM_OK;
		}
		if (__atomic_exchange_n(&big_in_flight, 1, __ATOMIC_ACQ_REL)) {
			j->release_s = 30;
			return DM_OK;
		}
		dm_sched_own_lock(s, 1);
	}
	char dir[PATH_MAX], dest[PATH_MAX];
	snprintf(dir, sizeof dir, "%s/fetch/%02x", dm_spool_root(), (unsigned) (j->id & 0xff));
	dm_mkdir_p(dir, NULL);
	snprintf(dest, sizeof dest, "%s/%lld.bin", dir, (long long) j->id);
	dm_fetch_req req = {
		.url = r.url,
		.dest = dest,
		.max_bytes = r.max_bytes,
		.rate_bytes_s = cfg->net_rate / (cfg->fetch_parallel ? cfg->fetch_parallel : 1),
		.timeout_s = 3600,
		.take_net_lock = big
	};
	dm_fetch_res res = {0};
	int rc = dm_fetch(&req, &res, err);
	if (big) {
		dm_sched_own_lock(s, -1);
		__atomic_store_n(&big_in_flight, 0, __ATOMIC_RELEASE);
	}
	// a held lock (another project, or one of our own restores) is a wait, not an attempt; 58 items
	// failed for good this way while the m13 backfill restored coredumps (2026-11-26)
	if (big && rc == DM_EREFUSE) {
		j->release_s = 60;
		return DM_OK;
	}
	if (rc == DM_ELIMIT) return DM_EDISCARD;
	// the server refuses for good; jsdelivr answers 403 for any file over its 50 MB limit
	if (rc == DM_ESUB &&
		(res.http_status == 403 || res.http_status == 404 || res.http_status == 410)) {
		if (res.http_status == 403 && strstr(r.url, "://cdn.jsdelivr.net/"))
			dm_err_set(err, DM_EDISCARD, "jsdelivr refuses files over 50 MB (http 403): %s", r.url);
		return DM_EDISCARD;
	}
	if (rc != DM_OK) return rc;
	dm_error e;
	if (dm_spool_register(db, dest, "item", j->id, &e) != DM_OK)
		return dm_err_set(err, e.code, "register artifact: %s", e.msg);
	dm_db_run(
		db, "UPDATE items SET bytes=?, artifact_sha=?, artifact_path=? WHERE id=?", "lssl",
		res.bytes, res.sha256, dest, j->id
	);
	dm_job_enqueue(db, "extract", j->id);
	return DM_OK;
}

// #endregion

// #region extract

typedef struct {
	dm_db* db;
	int64_t item;
	char domain[40];
	int validation;
	int64_t total, added;
	dm_error* err;
} xctx;

static int emit_wasm(void* u, const uint8_t* buf, size_t len, const char* origin) {
	(void) origin;
	xctx* x = u;
	char sha[65], path[PATH_MAX], dir[PATH_MAX];
	dm_error e;
	dm_sha256_hex(buf, len, sha);
	dm_bin_path(path, sizeof path, sha);
	snprintf(dir, sizeof dir, "%s/bin/%.2s", dm_spool_root(), sha);
	x->total++;
	int64_t bid = dm_db_i64(x->db, 0, "SELECT id FROM binaries WHERE sha256=?", "s", sha);
	if (!bid) {
		if (access(path, R_OK) != 0) {
			if (dm_mkdir_p(dir, &e) || dm_write_file(path, buf, len, &e)) {
				if (x->err) *x->err = e;
				return e.code ? e.code : DM_EIO;
			}
		}
		dm_db_run(
			x->db,
			"INSERT OR IGNORE INTO binaries(sha256, size, first_item, domain, path, validation, "
			"stage,"
			" status) VALUES(?,?,?,?,?,?,'static','pending')",
			"sllssi", sha, (int64_t) len, x->item, x->domain, path, x->validation
		);
		bid = dm_db_i64(x->db, 0, "SELECT id FROM binaries WHERE sha256=?", "s", sha);
		if (!bid) return dm_err_set(x->err, DM_EIO, "binary %.12s: no row after insert", sha);
		if (dm_db_changes(x->db) == 0) x->added--;
		x->added++;
		dm_spool_register(x->db, path, "binary", bid, &e);
		dm_job_enqueue(x->db, "static", bid);
	}
	dm_db_run(
		x->db, "INSERT OR IGNORE INTO binary_sources(binary, item) VALUES(?,?)", "ll", bid, x->item
	);
	return DM_OK;
}

static void walk_register(dm_db* db, const char* dir, int64_t item, int depth) {
	if (depth > 12) return;
	DIR* d = opendir(dir);
	if (!d) return;
	struct dirent* de;
	while ((de = readdir(d)) != NULL) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
		char p[PATH_MAX];
		struct stat st;
		snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
		if (lstat(p, &st) != 0) continue;
		if (S_ISDIR(st.st_mode)) {
			dm_spool_register_dir(db, p, "item", item, NULL);
			walk_register(db, p, item, depth + 1);
		}
		else if (S_ISREG(st.st_mode))
			dm_spool_register(db, p, "item", item, NULL);
	}
	closedir(d);
}

static int run_extract(dm_sched* s, dm_db* db, dm_job* j, dm_error* err) {
	(void) s;
	itemrow r;
	if (load_item(db, j->ref, &r))
		return dm_err_set(err, DM_EINVAL, "item %lld not found", (long long) j->ref);
	char* art = db_text(db, "SELECT artifact_path FROM items WHERE id=?", j->ref);
	if (!art) return dm_err_set(err, DM_EINVAL, "item %lld has no artifact", (long long) j->ref);
	xctx x = {.db = db, .item = j->ref, .err = err};
	char* dom = db_text(
		db, "SELECT domain FROM sources WHERE id=(SELECT source FROM items WHERE id=?)", j->ref
	);
	snprintf(x.domain, sizeof x.domain, "%s", dom ? dom : "mixed");
	free(dom);
	x.validation =
		dm_db_i64(
			db, 0,
			"SELECT grp='validation' FROM sources WHERE id=(SELECT source FROM items WHERE id=?)",
			"l", j->ref
		) != 0;
	char tmpl[PATH_MAX];
	snprintf(tmpl, sizeof tmpl, "%s/tmp/x%lld-XXXXXX", dm_spool_root(), (long long) j->ref);
	if (!mkdtemp(tmpl)) {
		free(art);
		return dm_err_set(err, DM_EIO, "mkdtemp: %s", strerror(errno));
	}
	dm_spool_register_dir(db, tmpl, "item", j->ref, NULL);
	int rc = dm_extract(art, r.hint, tmpl, r.max_bytes, emit_wasm, &x, err);
	free(art);
	walk_register(db, tmpl, j->ref, 0);
	if (rc == DM_OK)
		dm_log(
			DM_LOG_INFO, "extract item %lld: %lld binaries, %lld new", (long long) j->ref,
			(long long) x.total, (long long) x.added
		);
	// the size cap and the bomb guards reject by design; a retry hits the same cap
	if (rc == DM_ELIMIT) rc = DM_EDISCARD;
	return rc;
}

// #endregion

// #region static

static int size_class(int64_t size) {
	int sc = 0;
	for (int64_t t = 4096; size >= t && sc < 8; t *= 4) sc++;
	return sc;
}

static void maybe_codegen(
	dm_db* db, const dm_cfg* cfg, int64_t bid, const char* toolchain, int64_t size, int64_t family
) {
	if (dm_db_i64(db, 0, "SELECT count(*) FROM jobs WHERE stage='codegen'", "") >=
		cfg->codegen_quota)
		return;
	char bucket[96];
	snprintf(bucket, sizeof bucket, "cg:%s:%d", toolchain, size_class(size));
	int64_t cap = cfg->codegen_quota / (9 * 12);
	if (cap < 1) cap = 1;
	dm_db_run(db, "INSERT OR IGNORE INTO quota(bucket, n) VALUES(?, 0)", "s", bucket);
	if (dm_db_i64(db, 0, "SELECT n FROM quota WHERE bucket=?", "s", bucket) >= cap) return;
	if (family && dm_db_i64(
					  db, 0,
					  "SELECT count(*) FROM jobs j JOIN binaries b ON b.id=j.ref WHERE "
					  "j.stage='codegen' AND b.family=?",
					  "l", family
				  ) >= 3)
		return;
	dm_job_enqueue(db, "codegen", bid);
	if (dm_db_changes(db) == 1) dm_db_run(db, "UPDATE quota SET n=n+1 WHERE bucket=?", "s", bucket);
}

static int64_t json_num(const cJSON* o, const char* a, const char* b) {
	cJSON* v = cJSON_GetObjectItemCaseSensitive((cJSON*) o, a);
	if (b && cJSON_IsObject(v)) v = cJSON_GetObjectItemCaseSensitive(v, b);
	return cJSON_IsNumber(v) ? (int64_t) v->valuedouble : 0;
}

static void toolchain_of(const cJSON* rec, char* out, size_t n) {
	cJSON* t = cJSON_GetObjectItemCaseSensitive((cJSON*) rec, "toolchain");
	snprintf(out, n, "unknown");
	if (cJSON_IsString(t))
		snprintf(out, n, "%s", t->valuestring);
	else if (cJSON_IsObject(t)) {
		cJSON* nm = cJSON_GetObjectItemCaseSensitive(t, "name");
		if (!cJSON_IsString(nm)) nm = cJSON_GetObjectItemCaseSensitive(t, "toolchain");
		if (cJSON_IsString(nm)) snprintf(out, n, "%s", nm->valuestring);
	}
	for (char* c = out; *c; c++)
		if (*c == ':' || *c == ' ' || *c == '\'' || *c == '"') *c = '_';
}

static int run_static(dm_sched* s, dm_db* db, dm_job* j, dm_error* err) {
	const dm_cfg* cfg = dm_sched_cfg(s);
	int64_t bid = j->ref;
	dm_buf bytes = {0};
	int rc = dm_binary_load(db, bid, &bytes, err);
	if (rc) return rc;
	char sha[65];
	dm_sha256_hex(bytes.p, bytes.n, sha);
	char* lineage = db_text(
		db,
		"SELECT i.lineage_key FROM items i JOIN binaries b ON b.first_item=i.id"
		" WHERE b.id=?",
		bid
	);

	dm_static* st = NULL;
	dm_error perr = {0};
	double t0 = dm_mono();
	int prc = dm_static_analyze(bytes.p, bytes.n, &st, &perr);
	if (prc == DM_ENOTSUP) {
		dm_buf_free(&bytes);
		free(lineage);
		return dm_err_set(err, DM_ENOTSUP, "static analysis not built");
	}
	cJSON* rec = NULL;
	char toolchain[48] = "unknown", how[96] = "";
	int runnable = 0;
	if (prc == DM_OK) {
		dm_buf js = {0};
		if (dm_static_to_json(st, &js) == DM_OK) rec = cJSON_Parse((const char*) js.p);
		dm_buf_free(&js);
		runnable = dm_static_runnable(st, how, sizeof how) == 1;
	}
	if (!rec) {
		rec = cJSON_CreateObject();
		cJSON_AddBoolToObject(rec, "parse_ok", 0);
		cJSON_AddStringToObject(
			rec, "parse_error", prc == DM_OK ? "record was not valid json" : perr.msg
		);
		prc = prc == DM_OK ? DM_EINVAL : prc;
	}
	cJSON_DeleteItemFromObjectCaseSensitive(rec, "sha256");
	cJSON_AddStringToObject(rec, "sha256", sha);
	cJSON_DeleteItemFromObjectCaseSensitive(rec, "size");
	cJSON_AddNumberToObject(rec, "size", (double) bytes.n);
	toolchain_of(rec, toolchain, sizeof toolchain);

	int64_t family = 0;
	int urc;
	if (prc == DM_OK) {
		const uint32_t* mh = dm_static_minhash(st);
		urc = dm_db_run(
			db,
			"UPDATE binaries SET toolchain=?, runnable=?, minhash=?, parse_ok=1, stage='static',"
			" status='done' WHERE id=?",
			"sibl"
			"",
			toolchain, runnable, mh, (size_t) 256, bid
		);
	}
	else {
		urc = dm_db_run(
			db,
			"UPDATE binaries SET toolchain='unknown', runnable=0, parse_ok=0, stage='static',"
			" status='done' WHERE id=?",
			"l", bid
		);
	}
	// a busy database once dropped this write while the job still ended done, which left the binary
	// with no minhash and no family, and its adapter snapshots never priced (2026-11-26)
	if (urc != DM_OK) {
		cJSON_Delete(rec);
		if (st) dm_static_free(st);
		dm_buf_free(&bytes);
		free(lineage);
		return dm_err_set(
			err, DM_EIO, "static: cannot record binary %lld (database busy)", (long long) bid
		);
	}
	if (prc == DM_OK && dm_static_minhash(st)) {
		dm_error fe;
		int fam = dm_family_assign(db, bid, lineage, &fe);
		if (fam > 0)
			family = fam;
		else
			dm_log(DM_LOG_WARN, "family assignment for binary %lld: %s", (long long) bid, fe.msg);
	}
	if (prc == DM_OK) {
		cJSON* im = cJSON_GetObjectItemCaseSensitive(rec, "init_image");
		cJSON* wasi = cJSON_GetObjectItemCaseSensitive(rec, "wasi");
		int64_t exec = runnable;
		dm_db_run(
			db,
			"INSERT OR REPLACE INTO bstat(binary, init_pages, zero_pages, data_pages, unique_pages,"
			" data_bytes, placed_bytes, unplaced_bytes, code_bytes, wasi, executable)"
			" VALUES(?,?,?,?,?,?,?,?,?,?,?)",
			"lllllllllsl", bid, json_num(rec, "init_image", "pages"),
			json_num(rec, "init_image", "zero_pages"), json_num(rec, "init_image", "data_pages"),
			json_num(rec, "init_image", "unique_pages"), json_num(rec, "data", "bytes"),
			json_num(rec, "data", "placed_bytes"), json_num(rec, "data", "unplaced_bytes"),
			json_num(rec, "code_bytes", NULL), cJSON_IsString(wasi) ? wasi->valuestring : "none",
			exec
		);
		(void) im;
	}

	// the record gets what only the db knows
	char* dom = db_text(db, "SELECT domain FROM binaries WHERE id=?", bid);
	cJSON* srcs = cJSON_CreateArray();
	sqlite3_stmt* q;
	if (sqlite3_prepare_v2(
			db->h,
			"SELECT i.url FROM binary_sources bs JOIN items i ON i.id=bs.item"
			" WHERE bs.binary=? ORDER BY bs.item LIMIT 50",
			-1, &q, NULL
		) == SQLITE_OK) {
		sqlite3_bind_int64(q, 1, bid);
		while (sqlite3_step(q) == SQLITE_ROW)
			cJSON_AddItemToArray(srcs, cJSON_CreateString((const char*) sqlite3_column_text(q, 0)));
		sqlite3_finalize(q);
	}
	cJSON_DeleteItemFromObjectCaseSensitive(rec, "sources");
	cJSON_AddItemToObject(rec, "sources", srcs);
	cJSON_DeleteItemFromObjectCaseSensitive(rec, "domain");
	cJSON_AddStringToObject(rec, "domain", dom ? dom : "");
	free(dom);
	cJSON_DeleteItemFromObjectCaseSensitive(rec, "family");
	if (family)
		cJSON_AddNumberToObject(rec, "family", (double) family);
	else
		cJSON_AddNullToObject(rec, "family");
	cJSON_DeleteItemFromObjectCaseSensitive(rec, "near_dup_of");
	char* nd = db_text(
		db, "SELECT sha256 FROM binaries WHERE id=(SELECT near_dup_of FROM binaries WHERE id=?)",
		bid
	);
	if (nd)
		cJSON_AddStringToObject(rec, "near_dup_of", nd);
	else
		cJSON_AddNullToObject(rec, "near_dup_of");
	free(nd);
	cJSON_DeleteItemFromObjectCaseSensitive(rec, "ms");
	cJSON_AddNumberToObject(rec, "ms", (dm_mono() - t0) * 1000.0);

	char* line = cJSON_PrintUnformatted(rec);
	cJSON_Delete(rec);
	uint32_t init_pages = prc == DM_OK && st ? dm_init_extent(st) : 0;
	if (st) dm_static_free(st);
	dm_buf_free(&bytes);
	free(lineage);
	if (!line) return dm_err_set(err, DM_ENOMEM, "out of memory");

	int64_t size = dm_db_i64(db, 0, "SELECT size FROM binaries WHERE id=?", "l", bid);
	dm_job_enqueue(db, "store", bid);
	// every binary that parses gets its instantiate image priced, runnable or not; the image exists
	// before the dyn job, so a ladder root can name it as its parent
	dm_init_snapshot_enqueue(db, bid, init_pages);
	dm_q_update_binary(db, bid);
	// a module that arrived with snapshots from outside the engine is not run again
	if (runnable &&
		dm_db_i64(
			db, 0, "SELECT count(*) FROM snapshots WHERE binary=? AND run_dyn=0 AND ladder<>?",
			"li", bid, DM_LADDER_INIT
		) == 0)
		dm_job_enqueue(db, "dyn", bid);
	maybe_codegen(db, cfg, bid, toolchain, size, family);

	size_t n = strlen(line);
	char* out = realloc(line, n + 2);
	if (!out) {
		free(line);
		return dm_err_set(err, DM_ENOMEM, "out of memory");
	}
	out[n] = '\n';
	dm_ack ack = {"jobs", j->id, {0}};
	snprintf(ack.owner, sizeof ack.owner, "%s", j->owner);
	rc = dm_shard_put("static", out, n + 1, 1, &ack);
	free(out);
	if (rc) return dm_err_set(err, rc, "cannot buffer the static record");
	j->deferred = 1;
	return DM_OK;
}

// #endregion

// #region store and codegen

static int run_store(dm_sched* s, dm_db* db, dm_job* j, dm_error* err) {
	int64_t pack = dm_db_i64(
		db, 0,
		"SELECT b.pack FROM binaries b JOIN shards s ON s.id=b.pack WHERE b.id=? AND "
		"s.status<>'abandoned'",
		"l", j->ref
	);
	if (pack) return DM_OK;
	dm_buf bytes = {0};
	int rc = dm_binary_load(db, j->ref, &bytes, err);
	if (rc) return rc;
	char sha[65];
	dm_sha256_hex(bytes.p, bytes.n, sha);
	char* src = db_text(
		db, "SELECT i.source FROM items i JOIN binaries b ON b.first_item=i.id WHERE b.id=?", j->ref
	);
	char* tc = db_text(db, "SELECT toolchain FROM binaries WHERE id=?", j->ref);
	char extra[256];
	snprintf(extra, sizeof extra, "%s|%s", src ? src : "", tc ? tc : "unknown");
	for (char* c = extra; *c; c++)
		if (*c == '\t' || *c == '\n') *c = ' ';
	free(src);
	free(tc);
	int64_t shard = 0;
	uint64_t off = 0, clen = 0;
	rc = dm_pack_put(
		db, dm_sched_cfg(s), dm_sched_run_id(s), "bin", sha, bytes.p, bytes.n, extra, &shard, &off,
		&clen, err
	);
	dm_buf_free(&bytes);
	if (rc) return rc;
	dm_db_run(
		db, "UPDATE binaries SET pack=?, pack_off=?, pack_clen=?, stage='stored' WHERE id=?",
		"lll"
		"l",
		shard, (int64_t) off, (int64_t) clen, j->ref
	);
	return DM_OK;
}

static int find_node(char* out, size_t n) {
	const char* env = getenv("DERIVED_NODE");
	if (env && *env) {
		snprintf(out, n, "%s", env);
		return access(out, X_OK);
	}
	const char* path = getenv("PATH");
	while (path && *path) {
		const char* e = strchr(path, ':');
		size_t l = e ? (size_t) (e - path) : strlen(path);
		if (l && l < n - 6) {
			snprintf(out, n, "%.*s/node", (int) l, path);
			if (access(out, X_OK) == 0) return 0;
		}
		path += l + (e ? 1 : 0);
	}
	return -1;
}

#define CODEGEN_AS_BYTES (16ULL << 30)

static int run_codegen(dm_sched* s, dm_db* db, dm_job* j, dm_error* err) {
	(void) s;
	char path[PATH_MAX], node[PATH_MAX], script[PATH_MAX];
	int rc = ensure_binary_file(db, j->ref, path, sizeof path, err);
	if (rc) return rc;
	if (find_node(node, sizeof node) != 0) return dm_err_set(err, DM_ESUB, "node is not on PATH");
	snprintf(script, sizeof script, "%s/engine/tools/codegen.ts", dm_root());
	if (access(script, R_OK) != 0) {
		char exe[PATH_MAX];
		ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
		if (n > 0) {
			exe[n] = 0;
			char* sl = strrchr(exe, '/');
			if (sl) *sl = 0;
			snprintf(script, sizeof script, "%s/../tools/codegen.ts", exe);
		}
	}
	static const char* const modes[] = {"lazy", "liftoff", "turbofan"};
	dm_buf js = {0};
	dm_buf_put(&js, "{", 1);
	for (int i = 0; i < 3; i++) {
		dm_buf one = {0};
		rc = dm_codegen_probe(node, script, path, modes[i], CODEGEN_AS_BYTES, &one, err);
		if (rc) {
			dm_buf_free(&one);
			dm_buf_free(&js);
			return rc;
		}
		dm_buf_printf(
			&js, "%s\"%s\":%s", i ? "," : "", modes[i], one.p ? (const char*) one.p : "null"
		);
		dm_buf_free(&one);
	}
	dm_buf_put(&js, "}", 1);
	char* sha = db_text(db, "SELECT sha256 FROM binaries WHERE id=?", j->ref);
	dm_db_run(
		db, "INSERT OR REPLACE INTO codegen(binary, json) VALUES(?,?)", "ls", j->ref,
		(const char*) js.p
	);
	dm_buf line = {0};
	dm_buf_printf(&line, "{\"sha256\":\"%s\",\"codegen\":%s}\n", sha ? sha : "", js.p);
	rc = dm_shard_put("codegen", line.p, line.n, 1, NULL);
	dm_buf_free(&line);
	dm_buf_free(&js);
	free(sha);
	return rc ? dm_err_set(err, rc, "cannot buffer the codegen record") : DM_OK;
}

// #endregion

// #region dyn

int dm_dyn_discard_capped(dm_db* db, int cap) {
	char msg[64];
	snprintf(msg, sizeof msg, "family cap %d reached", cap);
	if (dm_db_run(
			db,
			"UPDATE jobs SET status='discarded', error=? WHERE stage='dyn' AND status='pending' AND"
			" ref IN (SELECT b.id FROM binaries b WHERE b.family IN (SELECT b2.family FROM jobs j2 "
			"JOIN binaries b2"
			" ON b2.id=j2.ref WHERE j2.stage='dyn' AND j2.status='done' AND b2.family IS NOT NULL"
			" GROUP BY b2.family HAVING count(*) >= ?))",
			"si", msg, cap
		) != DM_OK)
		return -1;
	return (int) dm_db_changes(db);
}

int dm_claim_dyn(dm_sched* s, dm_db* db, const dm_cfg* cfg, dm_job* j) {
	(void) s;
	// a family whose finished runs reached the cap never runs again; pending jobs left behind it
	// read as a stalled queue
	static double last_cap;
	double now = dm_mono();
	if (now - last_cap >= 600) {
		last_cap = now;
		int n = dm_dyn_discard_capped(db, cfg->family_cap);
		if (n > 0)
			dm_log(
				DM_LOG_INFO, "dyn: %d jobs discarded, their families reached family_cap %d", n,
				cfg->family_cap
			);
	}
	// the family count runs per candidate; ref IN (SELECT ...) counted every family of 28k binaries
	// inside the claim's UPDATE and held the write lock 7 to 16 s per claim (2026-11-26)
	// synthetic modules hold at most one dyn slot: 44 coredumps each outran the uplink (2026-11-26)
	char ex[900];
	snprintf(
		ex, sizeof ex,
		"EXISTS (SELECT 1 FROM binaries b WHERE b.id=jobs.ref AND (SELECT count(*) FROM binaries b2"
		" JOIN jobs j2 ON j2.stage='dyn' AND j2.ref=b2.id WHERE b2.family=b.family AND"
		" j2.status IN ('running','done')) < %d AND (COALESCE(b.domain,'')<>'synthetic' OR"
		" (SELECT count(*) FROM jobs jr JOIN binaries br ON br.id=jr.ref WHERE jr.stage='dyn' AND"
		" jr.status='running' AND br.domain='synthetic')=0))",
		cfg->family_cap
	);
	return claim_jobs(db, "dyn", ex, j);
}

static int run_dyn(dm_sched* s, dm_db* db, dm_job* j, dm_error* err) {
	const dm_cfg* cfg = dm_sched_cfg(s);
	int run = dm_sched_run_id(s);
	char path[PATH_MAX];
	int rc = ensure_binary_file(db, j->ref, path, sizeof path, err);
	if (rc) return rc;
	char* sha = db_text(db, "SELECT sha256 FROM binaries WHERE id=?", j->ref);
	char wasmtime[PATH_MAX];
	const char* home = getenv("HOME");
	snprintf(wasmtime, sizeof wasmtime, "%s/.wasmtime/bin/wasmtime", home ? home : "");
	dm_dyn_cfg dc = {
		.wasmtime = wasmtime,
		.docker = "docker",
		.image = "ubuntu:24.04",
		.timeout_s = 30,
		.max_memory = 1ULL << 30,
		.fuel_lo_log2 = 20,
		.fuel_hi_log2 = 34,
		.growth_steps = 8,
		.compile_s = 600
	};
	// one compile per binary, shared by its inputs; removed when the job ends
	char cache[PATH_MAX];
	if (!run_dir(cache, sizeof cache, "wtcache", run, j->ref, "dyn")) dc.cache_dir = cache;
	int ok_runs = 0, tried = 0, runnable = 0, limited = 0;
	dm_qcfg qc;
	dm_qcfg_load(db, &qc);
	// a ladder root has the instantiate image as its parent when the binary has one
	int64_t init_id = dm_db_i64(
		db, 0, "SELECT id FROM snapshots WHERE binary=? AND ladder=?", "li", j->ref, DM_LADDER_INIT
	);
	char last_err[256] = "";
	char inputs[256];
	snprintf(inputs, sizeof inputs, "%s", cfg->dyn_inputs);
	for (char *save = NULL, *in = strtok_r(inputs, ",", &save); in;
		 in = strtok_r(NULL, ",", &save)) {
		if (dm_db_i64(
				db, 0, "SELECT count(*) FROM runs_dyn WHERE binary=? AND input=?", "ls", j->ref, in
			))
			continue;
		char out_dir[PATH_MAX];
		if (run_dir(out_dir, sizeof out_dir, "snap", run, j->ref, in)) continue;
		dc.out_dir = out_dir;
		dm_dyn_result res;
		memset(&res, 0, sizeof res);
		dm_dyn_obs obs;
		memset(&obs, 0, sizeof obs);
		dm_error e = {0};
		tried++;
		int drc = dm_dyn_run_obs(&dc, path, in, &res, &obs, &e);
		// only the weak stub means "not built"; dyn.c's DM_ENOTSUP is a module it cannot run, and
		// passing that up disabled the whole stage until a restart (2026-11-26)
		if (drc == DM_ENOTSUP && !strcmp(e.msg, "not built yet")) {
			free(sha);
			if (dc.cache_dir) rm_tree(cache);
			return dm_err_set(err, DM_ENOTSUP, "dyn runs not built");
		}
		if (drc != DM_OK) {
			// dm_dyn_run returns DM_ENOTSUP for a module its run modes cannot start (no memory
			// export)
			if (drc != DM_ENOTSUP) runnable = 1;
			snprintf(last_err, sizeof last_err, "%s: %s", in, e.msg);
			dm_dyn_result_free(&res);
			// a compile over the limit fails every input the same way
			if (drc == DM_ELIMIT) {
				limited = 1;
				break;
			}
			continue;
		}
		// workload quality: pages of the last fuel-ladder snapshot that differ from the instantiate
		// image
		int64_t pages = -1;
		for (size_t i = res.nsnaps; i-- > 0;)
			if (res.snaps[i].ladder == 0) {
				pages = dm_q_pages_changed(path, res.snaps[i].path);
				break;
			}
		int q = dm_q_level(&qc, (int) res.nsnaps, obs.fuel_lo, pages);
		dm_buf js = {0};
		dm_q_result_json(&res, &obs, pages, q, &js);
		// every write is checked: a BEGIN or INSERT that lost the lock used to leave dm_db_last_id
		// at an older row, and snapshots recorded run and parent ids that never existed
		int bad = dm_db_begin(db) != DM_OK;
		bad = bad || dm_db_run(
						 db,
						 "INSERT INTO runs_dyn(binary, input, run, ingress, exited, exit_status, "
						 "determinism,"
						 " det_pages_differ, nsnaps, wall_s, json, stdout_bytes, stderr_bytes, "
						 "fuel_lo, fuel_hi,"
						 " pages_changed, env_mask, q) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
						 "lsiiiiiiidslllllii", j->ref, in, run, (int) res.ingress_bytes, res.exited,
						 res.exit_status, res.determinism, (int) res.det_pages_differ,
						 (int) res.nsnaps, res.wall_s, js.p ? (const char*) js.p : "{}",
						 (int64_t) obs.stdout_bytes, (int64_t) obs.stderr_bytes,
						 (int64_t) obs.fuel_lo, (int64_t) obs.fuel_hi, pages, (int) obs.env_mask, q
					 ) != DM_OK;
		int64_t rd = bad ? 0 : dm_db_last_id(db);
		int64_t* ids = calloc(res.nsnaps + 1, sizeof *ids);
		bad = bad || !ids;
		for (size_t i = 0; !bad && i < res.nsnaps; i++) {
			const dm_snap_info* si = &res.snaps[i];
			int64_t parent = si->parent >= 0 && (size_t) si->parent < i ? ids[si->parent] : init_id;
			bad = dm_db_run(
					  db,
					  "INSERT INTO snapshots(binary, run_dyn, ladder, fuel, mem_limit, parent, "
					  "path, status)"
					  " VALUES(?,?,?,?,?,?,?,'pending')",
					  "llillls", j->ref, rd, si->ladder, (int64_t) si->fuel,
					  (int64_t) si->mem_limit, parent, si->path
				  ) != DM_OK;
			if (!bad) ids[i] = dm_db_last_id(db);
			bad = bad || dm_job_enqueue(db, "price", ids[i]) != DM_OK;
		}
		if (!bad) dm_q_update_binary(db, j->ref);
		if (bad || dm_db_commit(db) != DM_OK) {
			// nothing of this input is recorded; the retried job runs it again over the same paths
			dm_db_rollback(db);
			free(ids);
			dm_buf_free(&js);
			dm_dyn_result_free(&res);
			free(sha);
			if (dc.cache_dir) rm_tree(cache);
			return dm_err_set(
				err, DM_EIO, "dyn %s: the run could not be recorded (database busy)", in
			);
		}
		for (size_t i = 0; ids && i < res.nsnaps; i++)
			dm_spool_register(db, res.snaps[i].path, "snapshot", ids[i], NULL);
		free(ids);
		dm_buf line = {0};
		dm_buf_printf(
			&line, "{\"sha256\":\"%s\",\"binary\":%lld,\"run\":%d,\"result\":%s}\n", sha ? sha : "",
			(long long) j->ref, run, js.p ? (const char*) js.p : "null"
		);
		dm_shard_put("dyn", line.p, line.n, 1, NULL);
		dm_buf_free(&line);
		dm_buf_free(&js);
		dm_dyn_result_free(&res);
		ok_runs++;
	}
	free(sha);
	if (dc.cache_dir) rm_tree(cache);
	if (tried && !ok_runs && (!runnable || limited))
		return dm_err_set(
			err, DM_EDISCARD, "%s: %s",
			limited ? "over the compile limit" : "no run mode can start this module", last_err
		);
	if (tried && !ok_runs) return dm_err_set(err, DM_ESUB, "no dyn input ran: %s", last_err);
	return DM_OK;
}

// #endregion

// #region price

typedef struct {
	dm_row_sink base;
	FILE* raw;
	dm_buf tsv;
	int64_t n;
	uint8_t flags; // or-ed into every row (DM_ROW_INIT for an instantiate image)
} rowsink;

// price memory in flight: a flat copy of cur, its view and its liveness mask, plus the parent and
// module copies. Jobs wait while the sum would pass the budget; one job always runs alone
static pthread_mutex_t pmem_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pmem_cv = PTHREAD_COND_INITIALIZER;
static uint64_t pmem_used;

static uint64_t price_mem_need(const dm_mem* cur, const dm_mem* par, const dm_mem* mod) {
	uint64_t n = 4 * cur->size + cur->size / 128;
	if (par) n += 2 * par->size;
	if (mod) n += 2 * mod->size;
	return n ? n : 1;
}

static void price_mem_acquire(uint64_t need, uint64_t budget) {
	pthread_mutex_lock(&pmem_mu);
	while (pmem_used && pmem_used + need > budget) pthread_cond_wait(&pmem_cv, &pmem_mu);
	pmem_used += need;
	pthread_mutex_unlock(&pmem_mu);
}

static void price_mem_release(uint64_t need) {
	pthread_mutex_lock(&pmem_mu);
	pmem_used -= need;
	pthread_cond_broadcast(&pmem_cv);
	pthread_mutex_unlock(&pmem_mu);
}

// #region instantiate image

// pages of memory 0 up to the end of the last placed active data segment that fits the initial
// memory; 0 when the module has no data to place
uint32_t dm_init_extent(const dm_static* st) {
	const dm_seg* segs;
	size_t n = dm_static_segments(st, &segs);
	uint64_t bytes = dm_static_initial_memory(st), end = 0;
	// dm_static_init_image refuses memories above 16 GiB, so no image job for them
	if (bytes > (1ULL << 34)) return 0;
	for (size_t i = 0; i < n; i++) {
		const dm_seg* g = &segs[i];
		if (!g->placed || g->mem != 0 || g->len == 0 || g->offset > bytes ||
			g->len > bytes - g->offset)
			continue;
		if (g->offset + g->len > end) end = g->offset + g->len;
	}
	uint64_t pages = (end + DM_PAGE - 1) / DM_PAGE;
	return pages > UINT32_MAX ? UINT32_MAX : (uint32_t) pages;
}

// the first `pages` pages of an instantiate image as their own sparse memory
int dm_init_image_trim(const dm_mem* full, uint32_t pages, dm_mem* out, dm_error* err) {
	if (!pages) return dm_err_set(err, DM_EINVAL, "the module places no data");
	if (dm_mem_init(out, (uint64_t) pages * DM_PAGE))
		return dm_err_set(err, DM_ENOMEM, "out of memory");
	for (uint32_t p = 0; p < pages && p < full->npages; p++) {
		const uint8_t* src = dm_mem_page(full, p);
		if (!src) continue;
		uint8_t* dst = dm_mem_page_rw(out, p);
		if (!dst) {
			dm_mem_free(out);
			return dm_err_set(err, DM_ENOMEM, "out of memory");
		}
		memcpy(dst, src, DM_PAGE);
	}
	return DM_OK;
}

// one price job for the instantiate image of a parsed binary; 0 when it has no data to place or
// the data reaches past DM_INIT_MAX_PAGES, 1 when the job was created
int dm_init_snapshot_enqueue(dm_db* db, int64_t bin, uint32_t pages) {
	if (!pages || pages > DM_INIT_MAX_PAGES) {
		if (pages)
			dm_db_event(
				db, "info", "binary %lld: instantiate image of %u pages is above the cap of %u",
				(long long) bin, (unsigned) pages, (unsigned) DM_INIT_MAX_PAGES
			);
		return 0;
	}
	if (dm_db_i64(
			db, 0, "SELECT count(*) FROM snapshots WHERE binary=? AND ladder=?", "li", bin,
			DM_LADDER_INIT
		))
		return 0;
	// a failed insert must not enqueue price for whatever row dm_db_last_id still names
	if (dm_db_run(
			db,
			"INSERT INTO snapshots(binary, run_dyn, ladder, fuel, mem_limit, parent, path, status)"
			" VALUES(?,0,?,0,0,0,'init:','pending')",
			"li", bin, DM_LADDER_INIT
		) != DM_OK)
		return 0;
	dm_job_enqueue(db, "price", dm_db_last_id(db));
	return 1;
}

// #endregion

static int row_put(dm_row_sink* sk, const dm_row* row) {
	rowsink* rs = (rowsink*) sk;
	dm_row copy = *row;
	copy.flags |= rs->flags;
	const dm_row* r = &copy;
	if (rs->raw) fwrite(r, sizeof *r, 1, rs->raw);
	dm_buf_printf(
		&rs->tsv, "%llu\t%u\t%u\t%u", (unsigned long long) r->bin_id, r->snap_id, r->page, r->family
	);
	for (int i = 0; i < DM_NPRED; i++) dm_buf_printf(&rs->tsv, "\t%u", r->cost[i]);
	dm_buf_printf(
		&rs->tsv, "\t%u\t%u\t%u\t%u\t%u\t%u", r->live, r->changed, r->h0_milli, r->best, r->flags,
		r->split
	);
	for (int i = 0; i < DM_NFEAT; i++) dm_buf_printf(&rs->tsv, "\t%.6g", (double) r->feat[i]);
	dm_buf_printf(&rs->tsv, "\n");
	rs->n++;
	return 0;
}

typedef struct {
	dm_sample_sink base;
	dm_db* db;
	const dm_cfg* cfg;
} samplesink;

int dm_sample_allowed(int split, int validation, int synthetic) {
	return split != 2 && !validation && !synthetic;
}

static uint64_t mix64(uint64_t z) {
	z += 0x9e3779b97f4a7c15ULL;
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
	return z ^ (z >> 31);
}

// a sample's rank inside its family: fixed by (binary, snapshot, page), so the kept set does not
// depend on the order offers arrive in and a retried price job offers the same ranks again
static int64_t sample_prio(const dm_sample* x) {
	uint64_t h = mix64(x->bin_id);
	h = mix64(h ^ x->snap_id);
	h = mix64(h ^ x->page);
	return (int64_t) (h >> 1);
}

typedef struct {
	int64_t slot, prio;
} slotrow;

static int slot_cb(void* u, sqlite3_stmt* st) {
	slotrow* r = u;
	r->slot = sqlite3_column_int64(st, 0);
	r->prio = sqlite3_column_int64(st, 1);
	return 1;
}

static void quota_add(dm_db* db, const char* bucket, int delta) {
	dm_db_run(
		db, "INSERT INTO quota(bucket, n) VALUES(?1, ?2) ON CONFLICT(bucket) DO UPDATE SET n=n+?2",
		"si", bucket, delta
	);
}

// pool.bin has no header; pool.fmt names the record size, so a pool written with an older dm_sample
// layout is refused instead of being read as shifted records
static int pool_format_ok(const char* dir) {
	char fmt[PATH_MAX], bin[PATH_MAX], want[48];
	snprintf(fmt, sizeof fmt, "%s/pool.fmt", dir);
	snprintf(bin, sizeof bin, "%s/pool.bin", dir);
	snprintf(want, sizeof want, "dm_sample %zu\n", sizeof(dm_sample));
	dm_buf b = {0};
	int ok;
	if (dm_read_file(fmt, &b, 64, NULL) == DM_OK) {
		ok = b.n == strlen(want) && memcmp(b.p, want, b.n) == 0;
	}
	else {
		struct stat st;
		ok = stat(bin, &st) != 0 || st.st_size == 0;
		if (ok) ok = dm_write_file(fmt, want, strlen(want), NULL) == DM_OK;
	}
	dm_buf_free(&b);
	return ok;
}

static int slot_write(int64_t slot, const dm_sample* x) {
	char path[PATH_MAX], dir[PATH_MAX];
	static int fmt_checked;
	dm_path(dir, sizeof dir, "keep/samples");
	dm_mkdir_p(dir, NULL);
	if (!fmt_checked) {
		if (!pool_format_ok(dir)) return DM_EREFUSE;
		fmt_checked = 1;
	}
	dm_path(path, sizeof path, "keep/samples/pool.bin");
	int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0664);
	if (fd < 0) return DM_EIO;
	ssize_t w = pwrite(fd, x, sizeof *x, (off_t) slot * (off_t) sizeof *x);
	close(fd);
	return w == (ssize_t) sizeof *x ? DM_OK : DM_EIO;
}

static pthread_mutex_t sample_mu = PTHREAD_MUTEX_INITIALIZER;

// bottom-k per family: a family keeps the (at most 2% of the pool) samples with the lowest rank
// among those offered, which is a uniform sample of its offers. When the pool is full a family
// below its cap takes the slot of the worst-ranked sample of the largest family. The kept set is
// exact while the pool has room and approximate after eviction begins.
int dm_sample_offer(dm_db* db, const dm_cfg* cfg, const dm_sample* x) {
	int64_t cap = cfg->sample_cap;
	if (cap <= 0) return 0;
	int64_t fam_cap = cap * 2 / 100;
	if (fam_cap < 1) fam_cap = 1;
	int64_t prio = sample_prio(x);
	char fb[48];
	snprintf(fb, sizeof fb, "samp:%u", x->family);
	int64_t slot = -1;
	int rc = 0;

	pthread_mutex_lock(&sample_mu);
	if (dm_db_begin(db)) {
		pthread_mutex_unlock(&sample_mu);
		return DM_EIO;
	}
	if (dm_db_i64(db, 0, "SELECT count(*) FROM sample_pool WHERE prio=?", "l", prio) != 0) {
		dm_db_rollback(db);
		pthread_mutex_unlock(&sample_mu);
		return 0;
	}
	int64_t total = dm_db_i64(db, 0, "SELECT n FROM quota WHERE bucket='samp:total'", "");
	int64_t fam_n = dm_db_i64(db, 0, "SELECT n FROM quota WHERE bucket=?", "s", fb);
	if (fam_n < fam_cap && total < cap) {
		slot = total;
		dm_db_run(
			db, "INSERT INTO sample_pool(slot, family, prio) VALUES(?,?,?)", "lil", slot,
			(int) x->family, prio
		);
		quota_add(db, "samp:total", 1);
		quota_add(db, fb, 1);
		rc = 1;
	}
	else {
		slotrow w = {-1, 0};
		int64_t victim_fam = x->family;
		if (fam_n < fam_cap) {
			// pool full, family below its cap: steal from the largest family when it is clearly
			// larger
			char big[48] = "";
			dm_db_str(
				db, big, sizeof big,
				"SELECT bucket FROM quota WHERE bucket LIKE 'samp:%' AND bucket<>'samp:total'"
				" ORDER BY n DESC, bucket LIMIT 1",
				""
			);
			int64_t big_n =
				big[0] ? dm_db_i64(db, 0, "SELECT n FROM quota WHERE bucket=?", "s", big) : 0;
			if (big[0] && (big_n > fam_n + 1 || fam_n == 0)) victim_fam = atoll(big + 5);
		}
		dm_db_each(
			db, "SELECT slot, prio FROM sample_pool WHERE family=? ORDER BY prio DESC LIMIT 1", "l",
			slot_cb, &w, victim_fam
		);
		if (w.slot >= 0 && (victim_fam != (int64_t) x->family || prio < w.prio)) {
			slot = w.slot;
			dm_db_run(
				db, "UPDATE sample_pool SET family=?, prio=? WHERE slot=?", "ill", (int) x->family,
				prio, slot
			);
			if (victim_fam != (int64_t) x->family) {
				char vb[48];
				snprintf(vb, sizeof vb, "samp:%lld", (long long) victim_fam);
				quota_add(db, vb, -1);
				quota_add(db, fb, 1);
			}
			rc = 1;
		}
	}
	if (rc == 1 && slot_write(slot, x) != DM_OK) {
		dm_db_rollback(db);
		rc = DM_EIO;
	}
	else if (dm_db_commit(db)) {
		dm_db_rollback(db);
		rc = DM_EIO;
	}
	pthread_mutex_unlock(&sample_mu);
	return rc;
}

static int cmp_i64(const void* a, const void* b) {
	int64_t x = *(const int64_t*) a, y = *(const int64_t*) b;
	return (x > y) - (x < y);
}

// drops the samples of the given snapshots: each hole takes the record of the last live slot, and
// pool.bin is cut to the new total because readers size the pool by the file
int dm_sample_drop(dm_db* db, const int64_t* snaps, size_t nsnaps, int64_t* dropped) {
	*dropped = 0;
	if (!nsnaps) return DM_OK;
	char path[PATH_MAX];
	dm_path(path, sizeof path, "keep/samples/pool.bin");
	int64_t* ids = malloc(nsnaps * sizeof *ids);
	dm_sample* x = malloc(sizeof *x);
	if (!ids || !x) {
		free(ids);
		free(x);
		return DM_ENOMEM;
	}
	memcpy(ids, snaps, nsnaps * sizeof *ids);
	qsort(ids, nsnaps, sizeof *ids, cmp_i64);
	const off_t R = (off_t) sizeof(dm_sample);
	pthread_mutex_lock(&sample_mu);
	int rc = DM_OK;
	uint8_t* hit = NULL;
	int fd = open(path, O_RDWR | O_CLOEXEC);
	int64_t total = dm_db_i64(db, 0, "SELECT n FROM quota WHERE bucket='samp:total'", "");
	if (fd < 0) {
		rc = errno == ENOENT ? DM_OK : DM_EIO;
		goto out;
	}
	hit = calloc((size_t) (total > 0 ? total : 1), 1);
	if (!hit) {
		rc = DM_ENOMEM;
		goto out;
	}
	int64_t nh = 0;
	for (int64_t s = 0; s < total; s++) {
		uint32_t sn;
		if (pread(fd, &sn, sizeof sn, s * R + (off_t) offsetof(dm_sample, snap_id)) !=
			(ssize_t) sizeof sn) {
			rc = DM_EIO;
			goto out;
		}
		int64_t k = sn;
		if (bsearch(&k, ids, nsnaps, sizeof *ids, cmp_i64)) hit[s] = 1, nh++;
	}
	if (!nh) goto out;
	if (dm_db_begin(db)) {
		rc = DM_EIO;
		goto out;
	}
	char fb[48];
	int64_t last = total - 1;
	for (int64_t s = 0; rc == DM_OK && s <= last; s++) {
		if (!hit[s]) continue;
		snprintf(
			fb, sizeof fb, "samp:%lld",
			(long long) dm_db_i64(db, 0, "SELECT family FROM sample_pool WHERE slot=?", "l", s)
		);
		quota_add(db, fb, -1);
		while (last > s && hit[last]) {
			snprintf(
				fb, sizeof fb, "samp:%lld",
				(long long)
					dm_db_i64(db, 0, "SELECT family FROM sample_pool WHERE slot=?", "l", last)
			);
			quota_add(db, fb, -1);
			dm_db_run(db, "DELETE FROM sample_pool WHERE slot=?", "l", last);
			last--;
		}
		if (last > s) {
			if (pread(fd, x, sizeof *x, last * R) != (ssize_t) sizeof *x ||
				pwrite(fd, x, sizeof *x, s * R) != (ssize_t) sizeof *x) {
				rc = DM_EIO;
				break;
			}
			// prio is unique, so the last row goes before its values move into the hole
			int64_t fam =
				dm_db_i64(db, 0, "SELECT family FROM sample_pool WHERE slot=?", "l", last);
			int64_t prio = dm_db_i64(db, 0, "SELECT prio FROM sample_pool WHERE slot=?", "l", last);
			dm_db_run(db, "DELETE FROM sample_pool WHERE slot=?", "l", last);
			if (dm_db_run(
					db, "UPDATE sample_pool SET family=?, prio=? WHERE slot=?", "lll", fam, prio, s
				)) {
				rc = DM_EIO;
				break;
			}
			last--;
		}
		else {
			dm_db_run(db, "DELETE FROM sample_pool WHERE slot=?", "l", s);
			last = s - 1;
		}
	}
	if (rc == DM_OK) {
		quota_add(db, "samp:total", (int) (last + 1 - total));
		if (dm_db_commit(db)) rc = DM_EIO;
	}
	if (rc != DM_OK) {
		dm_db_rollback(db);
		goto out;
	}
	*dropped = total - (last + 1);
	if (ftruncate(fd, (last + 1) * R) != 0) rc = DM_EIO;
out:
	if (fd >= 0) close(fd);
	pthread_mutex_unlock(&sample_mu);
	free(hit);
	free(ids);
	free(x);
	return rc;
}

static int sample_put(dm_sample_sink* sk, const dm_sample* x) {
	samplesink* ss = (samplesink*) sk;
	int rc = dm_sample_offer(ss->db, ss->cfg, x);
	if (rc != 1) return rc < 0 ? rc : 0;
	return dm_shard_put("samples", x, sizeof *x, 1, NULL);
}

typedef struct {
	char path[PATH_MAX], bpath[PATH_MAX], sha[65];
	int64_t bin, parent;
	int64_t family;
	int split, validation, synthetic, no_module, ladder;
} snaprow;

static int snap_cb(void* u, sqlite3_stmt* st) {
	snaprow* r = u;
	r->bin = sqlite3_column_int64(st, 0);
	snprintf(r->path, sizeof r->path, "%s", (const char*) sqlite3_column_text(st, 1));
	r->parent = sqlite3_column_int64(st, 2);
	r->family = sqlite3_column_int64(st, 3);
	r->split = sqlite3_column_int(st, 4);
	snprintf(r->sha, sizeof r->sha, "%s", (const char*) sqlite3_column_text(st, 5));
	r->validation = sqlite3_column_int(st, 6);
	r->synthetic = sqlite3_column_int(st, 7);
	r->no_module = sqlite3_column_int64(st, 8) == 0;
	r->ladder = sqlite3_column_int(st, 9);
	return 1;
}

// a coredump, or a raw little-endian memory image (*.mem; any length, padded to whole pages)
int dm_snapshot_load(const char* path, dm_mem* out, dm_error* err) {
	size_t n = strlen(path);
	if (n < 5 || strcmp(path + n - 4, ".mem") != 0) return dm_coredump_load(path, out, err);
	return dm_raw_image_load(path, out, err);
}

int dm_raw_image_load(const char* path, dm_mem* out, dm_error* err) {
	struct stat st;
	if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
		return dm_err_set(err, DM_EIO, "cannot read %s", path);
	if (st.st_size <= 0 || (uint64_t) st.st_size > (1ULL << 30))
		return dm_err_set(err, DM_EINVAL, "%s: a memory image must be 1 byte to 1 GiB", path);
	FILE* f = fopen(path, "rb");
	if (!f) return dm_err_set(err, DM_EIO, "open %s: %s", path, strerror(errno));
	uint64_t size = ((uint64_t) st.st_size + 65535u) & ~65535ull;
	int rc = dm_mem_init(out, size);
	if (rc) {
		fclose(f);
		return dm_err_set(err, rc, "out of memory for %s", path);
	}
	uint8_t page[DM_PAGE];
	for (uint32_t p = 0; rc == DM_OK; p++) {
		size_t got = fread(page, 1, DM_PAGE, f);
		if (got == 0) break;
		if (got < DM_PAGE) memset(page + got, 0, DM_PAGE - got);
		for (size_t i = 0; i < DM_PAGE; i++)
			if (page[i]) {
				uint8_t* dst = dm_mem_page_rw(out, p);
				if (!dst)
					rc = dm_err_set(err, DM_ENOMEM, "out of memory for %s", path);
				else
					memcpy(dst, page, DM_PAGE);
				break;
			}
		if (got < DM_PAGE) break;
	}
	fclose(f);
	if (rc) dm_mem_free(out);
	return rc;
}

typedef struct {
	double load, parse, snap, alloc, price, sync;
} price_ms;

// M4 per allocator: which recognizer validated the heap ("none" below its confidence floor)
static cJSON* alloc_json(const dm_alloc_map* a) {
	cJSON* o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "family", a->family);
	if (a->mode[0]) cJSON_AddStringToObject(o, "mode", a->mode);
	cJSON_AddNumberToObject(o, "confidence", round(a->confidence * 1000) / 1000);
	cJSON_AddNumberToObject(o, "dead_bytes", (double) a->dead_bytes);
	if (strcmp(a->family, "none")) {
		cJSON_AddNumberToObject(o, "live_bytes", (double) a->live_bytes);
		cJSON_AddNumberToObject(o, "meta_bytes", (double) a->meta_bytes);
		cJSON_AddNumberToObject(o, "a_max", (double) a->a_max);
		cJSON_AddNumberToObject(o, "trailing_free", (double) a->trailing_free);
		cJSON_AddNumberToObject(o, "top_bytes", (double) a->top_bytes);
		cJSON_AddNumberToObject(o, "heap_base_used", (double) a->heap_base_used);
	}
	return o;
}

static void stats_json(
	const dm_price_stats* p, const price_ms* ms, const dm_alloc_map* am, dm_buf* out
) {
	cJSON* o = cJSON_CreateObject();
	cJSON_AddNumberToObject(o, "pages", (double) p->pages);
	cJSON_AddNumberToObject(o, "live_pages", (double) p->live_pages);
	cJSON_AddNumberToObject(o, "dead_pages", (double) p->dead_pages);
	cJSON_AddNumberToObject(o, "zero_pages", (double) p->zero_pages);
	cJSON_AddNumberToObject(o, "raw_bytes", (double) p->raw_bytes);
	cJSON_AddNumberToObject(o, "cost_oracle", (double) p->cost_oracle);
	cJSON_AddNumberToObject(o, "cost_exact", (double) p->cost_exact);
	cJSON_AddNumberToObject(o, "cost_zstd1", (double) p->cost_zstd1);
	cJSON_AddNumberToObject(o, "cost_zstd1_live", (double) p->cost_zstd1_live);
	cJSON_AddNumberToObject(o, "verified", (double) p->verified);
	cJSON_AddNumberToObject(o, "verify_failures", (double) p->verify_failures);
	cJSON_AddNumberToObject(o, "samples_written", (double) p->samples_written);
	cJSON* a = cJSON_AddArrayToObject(o, "cost_by_pred");
	for (int i = 0; i < DM_NPRED; i++)
		cJSON_AddItemToArray(a, cJSON_CreateNumber((double) p->cost_by_pred[i]));
	a = cJSON_AddArrayToObject(o, "best_count");
	for (int i = 0; i < DM_NPRED; i++)
		cJSON_AddItemToArray(a, cJSON_CreateNumber((double) p->best_count[i]));
	a = cJSON_AddArrayToObject(o, "changed_hist");
	for (int i = 0; i < 13; i++)
		cJSON_AddItemToArray(a, cJSON_CreateNumber((double) p->changed_hist[i]));
	a = cJSON_AddArrayToObject(o, "decode_ns_median");
	for (int i = 0; i < DM_NPRED; i++)
		cJSON_AddItemToArray(a, cJSON_CreateNumber(p->decode_ns_median[i]));
	cJSON* m = cJSON_AddObjectToObject(o, "ms");
	cJSON_AddNumberToObject(m, "load", ms->load);
	cJSON_AddNumberToObject(m, "parse", ms->parse);
	cJSON_AddNumberToObject(m, "snap", ms->snap);
	cJSON_AddNumberToObject(m, "alloc", ms->alloc);
	cJSON_AddNumberToObject(m, "price", ms->price);
	cJSON_AddNumberToObject(m, "sync", ms->sync);
	if (am) cJSON_AddItemToObject(o, "alloc", alloc_json(am));
	char* t = cJSON_PrintUnformatted(o);
	if (t) dm_buf_put(out, t, strlen(t));
	free(t);
	cJSON_Delete(o);
}

// items of the fetch_first sources go first: in plain queue order wasmer's items, which feed dyn,
// sat behind hours of npm and pyodide downloads
static int claim_fetch(dm_sched* s, dm_db* db, const dm_cfg* cfg, dm_job* j) {
	(void) s, (void) cfg;
	char ids[512], extra[700] = "source IN (";
	if (dm_set_get(db, "fetch_first", ids, sizeof ids) == 0) {
		size_t n = strlen(extra);
		for (char *save = NULL, *t = strtok_r(ids, ",", &save); t; t = strtok_r(NULL, ",", &save))
			n += (size_t) snprintf(
				extra + n, sizeof extra > n ? sizeof extra - n : 0, "%s'%s'", n > 11 ? "," : "", t
			);
		if (n + 2 < sizeof extra && n > 11) {
			strcat(extra, ")");
			int rc = dm_lease_claim(db, "items", "pending", extra, j->owner, DM_LEASE_TTL, &j->id);
			if (rc != 0) return rc;
		}
	}
	return dm_lease_claim(db, "items", "pending", NULL, j->owner, DM_LEASE_TTL, &j->id);
}

static int claim_price(dm_sched* s, dm_db* db, const dm_cfg* cfg, dm_job* j) {
	(void) s, (void) cfg;
	// point lookups only: the old IN (SELECT ...) rebuilt a table of every snapshot per claim. A
	// child of an instantiate image (ladder 4) does not wait for its parent's job; the image comes
	// from the module an adapter snapshot (ladder 5) waits for its binary's family, so a module new
	// to the corpus is priced under its family's split rather than keeping its own (families own
	// the split)
	return claim_jobs(
		db, "price",
		"EXISTS (SELECT 1 FROM snapshots sn WHERE sn.id=jobs.ref AND (sn.parent IS NULL OR "
		"sn.parent=0 OR"
		" EXISTS (SELECT 1 FROM snapshots pp WHERE pp.id=sn.parent AND pp.ladder=4) OR"
		" EXISTS (SELECT 1 FROM jobs pj WHERE pj.stage='price' AND pj.ref=sn.parent AND "
		"pj.status='done'))"
		" AND (sn.ladder IS NOT 5 OR EXISTS (SELECT 1 FROM binaries bf WHERE bf.id=sn.binary AND"
		" bf.family IS NOT NULL)))",
		j
	);
}

static int run_price(dm_sched* s, dm_db* db, dm_job* j, dm_error* err) {
	const dm_cfg* cfg = dm_sched_cfg(s);
	snaprow r;
	memset(&r, 0, sizeof r);
	dm_db_each(
		db,
		"SELECT sn.binary, sn.path, COALESCE(sn.parent,0), COALESCE(b.family,0), "
		"COALESCE(b.split,0),"
		" b.sha256, COALESCE(b.validation,0) OR COALESCE(sn.validation,0), b.domain='synthetic',"
		" COALESCE(b.size,0), COALESCE(sn.ladder,0) FROM snapshots sn JOIN binaries b ON "
		"b.id=sn.binary"
		" WHERE sn.id=?",
		"l", snap_cb, &r, j->ref
	);
	if (!r.bin) return dm_err_set(err, DM_EINVAL, "snapshot %lld not found", (long long) j->ref);
	int is_init = r.ladder == DM_LADDER_INIT;
	// a capture keeps its binary in the validation group but is priced and sampled as training
	int capture = r.ladder == DM_LADDER_CAPTURE;
	if (capture) r.validation = 0;
	if (!is_init && !dm_snapshot_path_ok(r.path))
		return dm_err_set(
			err, DM_EREFUSE, "snapshot %lld is outside ROOT: %s", (long long) j->ref, r.path
		);
	if (is_init && r.no_module)
		return dm_err_set(
			err, DM_EINVAL, "snapshot %lld: an instantiate image needs its module",
			(long long) j->ref
		);

	price_ms ms = {0};
	double t0 = dm_mono();
	dm_buf bytes = {0};
	int rc = DM_OK;
	if (!r.no_module) rc = dm_binary_load(db, r.bin, &bytes, err);
	if (rc) return rc;
	ms.load = (dm_mono() - t0) * 1000.0;
	t0 = dm_mono();
	dm_static* st = NULL;
	dm_mem cur = {0}, par = {0}, img = {0};
	dm_alloc_map amap;
	memset(&amap, 0, sizeof amap);
	int have_cur = 0, have_par = 0, have_img = 0, have_map = 0;
	rowsink rs = {{row_put, NULL}, NULL, {0}, 0, (uint8_t) (is_init ? DM_ROW_INIT : 0)};
	const dm_mem* parp = NULL;
	uint64_t need = 0;
	if (!r.no_module) {
		rc = dm_static_analyze(bytes.p, bytes.n, &st, err);
		if (rc == DM_OK) {
			rc = dm_static_init_image(bytes.p, bytes.n, st, &img, err);
			have_img = rc == DM_OK;
		}
	}
	ms.parse = (dm_mono() - t0) * 1000.0;
	t0 = dm_mono();
	if (rc == DM_OK) {
		if (!is_init) rc = dm_snapshot_restore(db, j->ref, r.path, err);
		if (rc == DM_OK)
			rc = is_init ? dm_init_image_trim(&img, dm_init_extent(st), &cur, err)
						 : dm_snapshot_load(r.path, &cur, err);
		have_cur = rc == DM_OK;
	}
	if (rc == DM_OK && r.parent) {
		// the parent of a ladder root is the instantiate image: the module's own, full-size image
		int pladder =
			(int) dm_db_i64(db, 0, "SELECT ladder FROM snapshots WHERE id=?", "l", r.parent);
		char* pp = db_text(db, "SELECT path FROM snapshots WHERE id=?", r.parent);
		if (pladder == DM_LADDER_INIT && have_img)
			parp = &img;
		else if (pp && pladder != DM_LADDER_INIT && !dm_snapshot_path_ok(pp))
			rc = dm_err_set(err, DM_EREFUSE, "parent snapshot is outside ROOT");
		else if (!pp || pladder == DM_LADDER_INIT)
			rc = dm_err_set(err, DM_EINVAL, "parent snapshot is gone");
		else {
			rc = dm_snapshot_restore(db, r.parent, pp, err);
			if (rc == DM_OK) rc = dm_snapshot_load(pp, &par, err);
			have_par = rc == DM_OK;
			if (have_par) parp = &par;
		}
		free(pp);
	}
	ms.snap = (dm_mono() - t0) * 1000.0;
	if (rc == DM_OK) {
		need = price_mem_need(&cur, parp, is_init ? NULL : &img);
		price_mem_acquire(need, (uint64_t) cfg->mem_cap * 5 / 8);
	}
	t0 = dm_mono();
	dm_price_stats ps;
	memset(&ps, 0, sizeof ps);
	if (rc == DM_OK) {
		dm_error ae;
		have_map = !is_init && dm_alloc_recognize_snapshot(r.path, &cur, st, &amap, &ae) == DM_OK;
		ms.alloc = (dm_mono() - t0) * 1000.0;
		t0 = dm_mono();
		char rawp[PATH_MAX], vd[PATH_MAX];
		// instantiate-image rows stay out of the dirs the analysis reads: they are not live heaps;
		// only real-corpus images go to init-rows
		const char* sub = is_init        ? (r.validation  ? "init-rows-validation"
											: r.synthetic ? "init-rows-synthetic"
														  : "init-rows")
						  : capture      ? "rows-capture"
						  : r.validation ? "rows-validation"
						  : r.synthetic  ? "synthetic/rows"
										 : "rows";
		snprintf(vd, sizeof vd, "%s/keep/%s", dm_root(), sub);
		dm_mkdir_p(vd, NULL);
		snprintf(rawp, sizeof rawp, "%s/%lld.bin", vd, (long long) j->ref);
		rs.raw = fopen(rawp, "wb");
		if (rs.raw) {
			uint32_t hdr[4] = {0x31574f52u, DM_SCHEMA, (uint32_t) sizeof(dm_row), 0};
			fwrite("DMROWS01", 1, 8, rs.raw);
			fwrite(hdr, sizeof hdr, 1, rs.raw);
		}
		samplesink ss = {{sample_put, NULL}, db, cfg};
		dm_price_cfg pc = {
			.bin_id = (uint64_t) r.bin,
			.snap_id = is_init ? 0 : (uint32_t) j->ref,
			.family = (uint32_t) r.family,
			.split = (uint8_t) r.split,
			.sample_threshold = cfg->sample_threshold,
			.verify = r.validation || capture ? 1 : 16,
			.time_decode_every = 256
		};
		rc = dm_price_snapshot(
			&pc, &cur, parp, have_img && !is_init ? &img : NULL, have_map ? &amap : NULL, &rs.base,
			dm_sample_allowed(r.split, r.validation, r.synthetic) ? &ss.base : NULL, &ps, err
		);
		ms.price = (dm_mono() - t0) * 1000.0;
		t0 = dm_mono();
		if (rs.raw) {
			if (rc == DM_OK) {
				uint32_t cnt = (uint32_t) rs.n;
				fseek(rs.raw, 20, SEEK_SET);
				fwrite(&cnt, sizeof cnt, 1, rs.raw);
			}
			fflush(rs.raw);
			fsync(fileno(rs.raw));
			fclose(rs.raw);
		}
		ms.sync = (dm_mono() - t0) * 1000.0;
	}
	dm_alloc_map arec;
	memset(&arec, 0, sizeof arec);
	if (have_map) {
		snprintf(arec.family, sizeof arec.family, "%s", amap.family);
		arec.confidence = amap.confidence;
		arec.dead_bytes = amap.dead_bytes;
		dm_alloc_map_free(&amap);
	}
	if (have_cur) dm_mem_free(&cur);
	if (have_par) dm_mem_free(&par);
	if (have_img) dm_mem_free(&img);
	if (st) dm_static_free(st);
	dm_buf_free(&bytes);
	if (need) price_mem_release(need);
	if (rc != DM_OK) {
		dm_buf_free(&rs.tsv);
		return rc;
	}
	dm_buf sj = {0};
	stats_json(&ps, &ms, have_map ? &arec : NULL, &sj);
	dm_db_run(
		db, "INSERT OR REPLACE INTO snap_stats(snapshot, json) VALUES(?,?)", "ls", j->ref,
		(const char*) sj.p
	);
	dm_db_run(db, "UPDATE snapshots SET status='priced' WHERE id=?", "l", j->ref);
	dm_buf_free(&sj);
	if (!is_init) dm_job_enqueue(db, "snappack", j->ref);
	if (!r.synthetic) {
		// a re-priced snapshot has new base rows, so its sidecar is built again
		dm_job_enqueue(db, "m13", j->ref);
		dm_db_run(
			db,
			"UPDATE jobs SET status='pending', attempts=0, next_try=0, error=NULL, lease_owner=NULL"
			" WHERE stage='m13' AND ref=? AND status IN ('done','failed')",
			"l", j->ref
		);
	}
	dm_ack ack = {"jobs", j->id, {0}};
	snprintf(ack.owner, sizeof ack.owner, "%s", j->owner);
	const char* kind = capture        ? "rows-capture"
					   : r.validation ? "rows-validation"
					   : r.synthetic  ? "rows-synthetic"
									  : "rows";
	rc = dm_shard_put(kind, rs.tsv.p ? rs.tsv.p : (const uint8_t*) "", rs.tsv.n, rs.n, &ack);
	dm_buf_free(&rs.tsv);
	if (rc) return dm_err_set(err, rc, "cannot buffer the rows");
	j->deferred = 1;
	return DM_OK;
}

// records the allocator recognition of a snapshot priced before snap_stats carried it: the snapshot
// comes back from its pack if reaped, and its stats row gains "alloc"
int dm_alloc_run(dm_sched* s, dm_db* db, dm_job* j, dm_error* err) {
	(void) s;
	snaprow r;
	memset(&r, 0, sizeof r);
	dm_db_each(
		db,
		"SELECT sn.binary, sn.path, COALESCE(sn.parent,0), COALESCE(b.family,0), "
		"COALESCE(b.split,0),"
		" b.sha256, COALESCE(b.validation,0) OR COALESCE(sn.validation,0), b.domain='synthetic',"
		" COALESCE(b.size,0), COALESCE(sn.ladder,0) FROM snapshots sn JOIN binaries b ON "
		"b.id=sn.binary"
		" WHERE sn.id=?",
		"l", snap_cb, &r, j->ref
	);
	if (!r.bin) return dm_err_set(err, DM_EINVAL, "snapshot %lld not found", (long long) j->ref);
	if (r.ladder == DM_LADDER_INIT || r.synthetic) return DM_OK;
	if (!dm_snapshot_path_ok(r.path))
		return dm_err_set(
			err, DM_EREFUSE, "snapshot %lld is outside ROOT: %s", (long long) j->ref, r.path
		);
	if (!dm_db_i64(db, 0, "SELECT count(*) FROM snap_stats WHERE snapshot=?", "l", j->ref))
		return dm_err_set(err, DM_EINVAL, "snapshot %lld is not priced", (long long) j->ref);
	dm_buf bytes = {0};
	dm_static* st = NULL;
	dm_mem cur = {0};
	int rc = DM_OK, have_cur = 0;
	if (!r.no_module) {
		rc = dm_binary_load(db, r.bin, &bytes, err);
		if (rc == DM_OK) rc = dm_static_analyze(bytes.p, bytes.n, &st, err);
	}
	if (rc == DM_OK) rc = dm_snapshot_restore(db, j->ref, r.path, err);
	if (rc == DM_OK) {
		rc = dm_snapshot_load(r.path, &cur, err);
		have_cur = rc == DM_OK;
	}
	dm_alloc_map amap;
	memset(&amap, 0, sizeof amap);
	if (rc == DM_OK) rc = dm_alloc_recognize_snapshot(r.path, &cur, st, &amap, err);
	if (rc == DM_OK) {
		cJSON* a = alloc_json(&amap);
		char* t = a ? cJSON_PrintUnformatted(a) : NULL;
		if (!t ||
			dm_db_run(
				db,
				"UPDATE snap_stats SET json=json_set(json, '$.alloc', json(?)) WHERE snapshot=?",
				"sl", t, j->ref
			) != DM_OK)
			rc = dm_err_set(
				err, DM_EIO, "snapshot %lld: cannot record the allocator", (long long) j->ref
			);
		free(t);
		cJSON_Delete(a);
		dm_alloc_map_free(&amap);
	}
	if (have_cur) dm_mem_free(&cur);
	if (st) dm_static_free(st);
	dm_buf_free(&bytes);
	return rc;
}

int dm_alloc_backfill(dm_db* db, int per_family) {
	// corpus runs: the per_family largest snapshots of each binary family; adapter runs: every one
	if (dm_db_run(
			db,
			"INSERT OR IGNORE INTO jobs(stage, ref, updated) SELECT 'alloc', id, ? FROM ("
			" SELECT sn.id, sn.ladder, ROW_NUMBER() OVER (PARTITION BY b.family ORDER BY"
			" json_extract(ss.json,'$.pages') DESC, sn.id) rk FROM snapshots sn JOIN snap_stats ss "
			"ON ss.snapshot=sn.id"
			" JOIN binaries b ON b.id=sn.binary WHERE b.domain<>'synthetic' AND (sn.ladder IS NULL "
			"OR sn.ladder<>4)"
			" AND json_extract(ss.json,'$.alloc') IS NULL) WHERE ladder=5 OR rk<=? OR ?<=0",
			"lii", dm_now(), per_family, per_family
		) != DM_OK)
		return -1;
	return (int) dm_db_changes(db);
}

static int run_snappack(dm_sched* s, dm_db* db, dm_job* j, dm_error* err) {
	if (dm_db_i64(
			db, 0,
			"SELECT sn.pack FROM snapshots sn JOIN shards s ON s.id=sn.pack WHERE sn.id=?"
			" AND s.status<>'abandoned'",
			"l", j->ref
		))
		return DM_OK;
	char* path = db_text(db, "SELECT path FROM snapshots WHERE id=?", j->ref);
	char* sha = db_text(
		db, "SELECT b.sha256 FROM snapshots sn JOIN binaries b ON b.id=sn.binary WHERE sn.id=?",
		j->ref
	);
	if (!path) {
		free(sha);
		return dm_err_set(err, DM_EINVAL, "snapshot %lld not found", (long long) j->ref);
	}
	dm_buf b = {0};
	int rc = dm_read_file(path, &b, (size_t) (1200u << 20), err);
	if (rc == DM_OK) {
		char name[64], extra[128];
		snprintf(name, sizeof name, "snap-%lld", (long long) j->ref);
		snprintf(extra, sizeof extra, "%s", sha ? sha : "");
		int64_t shard = 0;
		uint64_t off = 0, clen = 0;
		rc = dm_pack_put(
			db, dm_sched_cfg(s), dm_sched_run_id(s), "snap", name, b.p, b.n, extra, &shard, &off,
			&clen, err
		);
		if (rc == DM_OK)
			dm_db_run(
				db, "UPDATE snapshots SET pack=?, pack_off=?, pack_clen=? WHERE id=?", "llll",
				shard, (int64_t) off, (int64_t) clen, j->ref
			);
	}
	dm_buf_free(&b);
	free(path);
	free(sha);
	return rc;
}

// #endregion

// #region upload

static int upload_one(
	dm_db* db, const dm_r2* r2, const char* key, const char* path, const char* meta, char md5[33],
	dm_error* err
) {
	int rc = dm_r2_put_verified(r2, key, path, meta, md5, err);
	if (rc == DM_OK) {
		dm_error e;
		if (dm_spool_mark_uploaded(db, path, key, md5, &e) != DM_OK)
			dm_log(DM_LOG_WARN, "uploaded %s but cannot mark it: %s", key, e.msg);
	}
	return rc;
}

typedef struct {
	char kind[24], path[PATH_MAX], key[300], idx[PATH_MAX];
	int run;
	int64_t rows, bytes, seq;
} shardrow;

static int shard_cb(void* u, sqlite3_stmt* st) {
	shardrow* r = u;
	snprintf(r->kind, sizeof r->kind, "%s", (const char*) sqlite3_column_text(st, 0));
	snprintf(r->path, sizeof r->path, "%s", (const char*) sqlite3_column_text(st, 1));
	snprintf(r->key, sizeof r->key, "%s", (const char*) sqlite3_column_text(st, 2));
	const char* ix = (const char*) sqlite3_column_text(st, 3);
	snprintf(r->idx, sizeof r->idx, "%s", ix ? ix : "");
	r->run = sqlite3_column_int(st, 4);
	r->rows = sqlite3_column_int64(st, 5);
	r->bytes = sqlite3_column_int64(st, 6);
	r->seq = sqlite3_column_int64(st, 7);
	return 1;
}

static int run_upload(dm_sched* s, dm_db* db, dm_job* j, dm_error* err) {
	(void) s;
	shardrow r;
	memset(&r, 0, sizeof r);
	dm_db_each(
		db,
		"SELECT kind, path, r2_key, idx_path, COALESCE(run,0), COALESCE(rows,0), COALESCE(bytes,0),"
		" COALESCE(seq,0) FROM shards WHERE id=?",
		"l", shard_cb, &r, j->id
	);
	if (!r.path[0]) return dm_err_set(err, DM_EINVAL, "shard %lld not found", (long long) j->id);
	// uploaded, verified and reaped, but the shard row lost its update (a write that hit a locked
	// database): the registry holds the verified md5, so record that instead of failing on the file
	if (access(r.path, F_OK) != 0) {
		char vm[40] = "";
		if (dm_db_str(
				db, vm, sizeof vm,
				"SELECT md5 FROM spool_files WHERE path=? AND r2_key=? AND"
				" uploaded=1 AND reaped=1",
				"ss", r.path, r.key
			) == DM_OK &&
			vm[0]) {
			dm_db_run(db, "UPDATE shards SET md5=? WHERE id=?", "sl", vm, j->id);
			dm_log(
				DM_LOG_WARN,
				"shard %lld was uploaded and reaped before its row was marked; recorded from the"
				" registry",
				(long long) j->id
			);
			return DM_OK;
		}
	}
	dm_r2 r2;
	dm_error ie;
	int rc = dm_r2_init(&r2, &ie);
	if (rc == DM_ENOTSUP) return dm_err_set(err, DM_ENOTSUP, "r2 not built");
	if (rc != DM_OK) {
		dm_ctl_put(db, "r2:status", ie.msg);
		j->release_s = 300;
		return DM_OK;
	}
	dm_ctl_put(db, "r2:status", "ok");
	char meta[256], md5[33], md5b[33];
	snprintf(
		meta, sizeof meta, "schema=%d\nengine=derived-1\nrun=%d\nrows=%lld\nkind=%s\n", DM_SCHEMA,
		r.run, (long long) r.rows, r.kind
	);
	rc = upload_one(db, &r2, r.key, r.path, meta, md5, err);
	if (rc) return rc;
	if (r.idx[0]) {
		char key2[320];
		size_t kl = strlen(r.key);
		snprintf(key2, sizeof key2, "%.*s.idx.tsv.zst", (int) (kl > 4 ? kl - 4 : kl), r.key);
		rc = upload_one(db, &r2, key2, r.idx, meta, md5b, err);
		if (rc) return rc;
	}
	char sha[65];
	dm_sha256_file(r.path, sha, NULL, NULL);
	dm_buf mj = {0};
	dm_buf_printf(
		&mj,
		"{\"kind\":\"%s\",\"key\":\"%s\",\"sha256\":\"%s\",\"md5\":\"%s\",\"size\":%lld,\"rows\":%"
		"lld,"
		"\"schema\":%d,\"engine\":\"derived-1\",\"run\":%d}\n",
		r.kind, r.key, sha, md5, (long long) r.bytes, (long long) r.rows, DM_SCHEMA, r.run
	);
	char mpath[PATH_MAX], mkey[200];
	snprintf(mpath, sizeof mpath, "%s/out/manifest-%lld.json", dm_spool_root(), (long long) j->id);
	snprintf(
		mkey, sizeof mkey, "derived/v1/manifests/%d/%s-%06lld.json", r.run, r.kind,
		(long long) r.seq
	);
	dm_error e;
	if (dm_write_file(mpath, mj.p, mj.n, &e) == DM_OK &&
		dm_spool_register(db, mpath, "manifest", j->id, &e) == DM_OK) {
		char md5m[33];
		if (upload_one(db, &r2, mkey, mpath, meta, md5m, &e) != DM_OK)
			dm_log(DM_LOG_WARN, "manifest %s not uploaded: %s", mkey, e.msg);
	}
	dm_buf_free(&mj);
	dm_db_run(db, "UPDATE shards SET md5=? WHERE id=?", "sl", md5, j->id);
	dm_log(DM_LOG_INFO, "uploaded %s", r.key);
	return DM_OK;
}

// #endregion

// #region discovery record

// copies keep/discovery[/lab]/last.json into the discovery table: the real epoch N is row N, a lab
// epoch is row -N, so status (max epoch) and report count only real ones. 1 recorded, 0 nothing to
// record
int dm_discovery_record(dm_db* db, int lab) {
	char path[PATH_MAX];
	if (dm_path(
			path, sizeof path, lab ? "keep/discovery/lab/last.json" : "keep/discovery/last.json"
		) != DM_OK)
		return 0;
	dm_buf b = {0};
	if (dm_read_file(path, &b, 1u << 20, NULL) != DM_OK) {
		dm_buf_free(&b);
		return 0;
	}
	dm_buf_put(&b, "", 1);
	cJSON* j = cJSON_Parse((const char*) b.p);
	cJSON* ep = j ? cJSON_GetObjectItemCaseSensitive(j, "epoch") : NULL;
	int rc = 0;
	if (cJSON_IsNumber(ep) && ep->valuedouble >= 1) {
		int64_t e = (int64_t) ep->valuedouble;
		dm_db_run(
			db, "INSERT OR REPLACE INTO discovery(epoch, json) VALUES(?,?)", "ls", lab ? -e : e,
			(const char*) b.p
		);
		rc = 1;
	}
	cJSON_Delete(j);
	dm_buf_free(&b);
	return rc;
}

// #endregion

// #region analysis inputs

typedef struct {
	dm_buf* out;
} jl;

static int stats_cb(void* u, sqlite3_stmt* st) {
	dm_buf* out = u;
	cJSON* stats = cJSON_Parse((const char*) sqlite3_column_text(st, 4));
	if (!stats) return 0;
	cJSON* o = cJSON_CreateObject();
	double snap = (double) sqlite3_column_int64(st, 0);
	cJSON_AddNumberToObject(o, "snap", snap);
	cJSON_AddNumberToObject(o, "snap_id", snap);
	cJSON_AddNumberToObject(o, "bin_id", (double) sqlite3_column_int64(st, 1));
	cJSON_AddNumberToObject(o, "family", (double) sqlite3_column_int64(st, 2));
	cJSON_AddNumberToObject(o, "split", (double) sqlite3_column_int64(st, 3));
	cJSON_AddNumberToObject(o, "q", (double) sqlite3_column_int64(st, 5));
	cJSON_AddNumberToObject(o, "parent", (double) sqlite3_column_int64(st, 6));
	cJSON_AddNumberToObject(o, "chain", (double) sqlite3_column_int64(st, 7));
	if (sqlite3_column_int64(st, 8) > 0)
		cJSON_AddNumberToObject(o, "fuel_gap", (double) sqlite3_column_int64(st, 8));
	cJSON_AddNumberToObject(o, "ladder", (double) sqlite3_column_int64(st, 9));
	const char* wf = (const char*) sqlite3_column_text(st, 10);
	if (wf && *wf) cJSON_AddStringToObject(o, "wfamily", wf);
	cJSON* med = cJSON_GetObjectItemCaseSensitive(stats, "decode_ns_median");
	if (med) cJSON_AddItemToObject(o, "decode_ns_median", cJSON_Duplicate(med, 1));
	cJSON_AddItemToObject(o, "stats", stats);
	char* t = cJSON_PrintUnformatted(o);
	if (t) {
		dm_buf_put(out, t, strlen(t));
		dm_buf_put(out, "\n", 1);
	}
	free(t);
	cJSON_Delete(o);
	return 0;
}

typedef struct {
	dm_buf* out;
	int64_t last_family;
} gl;

static int group_cb(void* u, sqlite3_stmt* st) {
	gl* g = u;
	int64_t fam = sqlite3_column_int64(st, 0);
	if (fam == g->last_family) return 0;
	g->last_family = fam;
	dm_buf_printf(g->out, "%lld\t%s\n", (long long) fam, (const char*) sqlite3_column_text(st, 1));
	return 0;
}

static int mixed_cb(void* u, sqlite3_stmt* st) {
	dm_buf_printf((dm_buf*) u, "%lld\n", (long long) sqlite3_column_int64(st, 0));
	return 0;
}

// keep/snap_stats.jsonl and keep/groups.tsv for dm_analysis_run; validation binaries stay out
static int analysis_inputs(dm_db* db, int synthetic, dm_error* err) {
	char path[PATH_MAX];
	const char* dir = synthetic ? "keep/synthetic" : "keep";
	dm_buf a = {0}, b = {0};
	// a chain starts at a snapshot with no parent, or whose parent is the instantiate image (ladder
	// 4, which is not in the output); parent is 0 for a root and the root's id names the chain
	const char* cte = "WITH RECURSIVE ch(id, root) AS (SELECT sn.id, sn.id FROM snapshots sn WHERE "
					  "sn.ladder IS NOT 4 AND (COALESCE(sn.parent,0)<=0 OR"
					  " EXISTS (SELECT 1 FROM snapshots p WHERE p.id=sn.parent AND p.ladder=4))"
					  " UNION ALL SELECT c.id, ch.root FROM snapshots c JOIN ch ON c.parent=ch.id "
					  "WHERE c.ladder IS NOT 4) ";
	const char* cols =
		// adapter snapshots (ladder 5) carry their run's Q; every other row keeps the binary's Q,
		// which ignores adapter runs, so the historical Q3-F rows do not move
		"SELECT ss.snapshot, sn.binary, COALESCE(b.family,0), COALESCE(b.split,0), ss.json,"
		" CASE WHEN sn.ladder=5 THEN COALESCE((SELECT r.q FROM runs_dyn r WHERE r.id=sn.run_dyn), "
		"0)"
		" ELSE COALESCE(b.q,0) END,"
		" CASE WHEN COALESCE(ch.root, sn.id)=sn.id THEN 0 ELSE sn.parent END, COALESCE(ch.root, "
		"sn.id),"
		// fuel gap to the parent on the fuel ladder (each rung doubles), for M8 by interval
		" CASE WHEN sn.ladder=0 AND pp.ladder=0 THEN sn.fuel - pp.fuel ELSE -1 END,"
		// the ladder tells corpus from adapter snapshots, and the workload family names an adapter
		// snapshot's family unit (the family column is its binary's)
		" COALESCE(sn.ladder, 0),"
		" CASE WHEN sn.ladder=5 THEN (SELECT w.wfamily FROM workloads w WHERE w.run_dyn=sn.run_dyn"
		" ORDER BY w.id LIMIT 1) END FROM"
		" snap_stats ss JOIN snapshots sn ON sn.id=ss.snapshot JOIN binaries b ON b.id=sn.binary"
		" LEFT JOIN snapshots pp ON pp.id=sn.parent LEFT JOIN ch ON ch.id=sn.id WHERE ";
	char sql[2600];
	snprintf(
		sql, sizeof sql, "%s%s%s ORDER BY ss.snapshot", cte, cols,
		synthetic
			? "b.domain='synthetic' AND sn.validation=0 AND sn.ladder IS NOT 4"
			: "b.validation=0 AND sn.validation=0 AND sn.ladder IS NOT 4 AND b.domain<>'synthetic'"
	);
	dm_db_each(db, sql, "", stats_cb, &a);
	gl g = {&b, -1};
	dm_db_each(
		db,
		synthetic ? "SELECT family, toolchain, count(*) c FROM binaries WHERE family IS NOT NULL "
					"AND toolchain"
					" IS NOT NULL AND domain='synthetic' GROUP BY family, toolchain ORDER BY "
					"family, c DESC,"
					" toolchain"
				  : "SELECT family, toolchain, count(*) c FROM binaries WHERE family IS NOT NULL "
					"AND toolchain"
					" IS NOT NULL AND validation=0 AND domain<>'synthetic' GROUP BY family, "
					"toolchain ORDER BY"
					" family, c DESC, toolchain",
		"", group_cb, &g
	);
	// one domain per family: the most common among its binaries
	dm_buf dmn = {0};
	gl gd = {&dmn, -1};
	dm_db_each(
		db,
		synthetic
			? "SELECT family, domain, count(*) c FROM binaries WHERE family IS NOT NULL AND "
			  "domain='synthetic'"
			  " GROUP BY family, domain ORDER BY family, c DESC, domain"
			// the corpus calls one domain by two names in places; mixed is no domain
			: "SELECT family, d, count(*) c FROM (SELECT family, CASE domain WHEN 'image' THEN "
			  "'images'"
			  " WHEN 'xml' THEN 'xml-data' WHEN 'text' THEN 'text-processing' ELSE domain END d "
			  "FROM binaries"
			  " WHERE family IS NOT NULL AND domain IS NOT NULL AND domain<>'' AND validation=0 AND"
			  " domain NOT IN ('synthetic', 'mixed')) GROUP BY family, d ORDER BY family, c DESC, "
			  "d",
		"", group_cb, &gd
	);
	char rel[64];
	snprintf(rel, sizeof rel, "%s/snap_stats.jsonl", dir);
	int rc = dm_path(path, sizeof path, rel);
	if (rc == DM_OK && synthetic) {
		char d[PATH_MAX];
		dm_path(d, sizeof d, dir);
		rc = dm_mkdir_p(d, err);
	}
	if (rc == DM_OK) rc = dm_write_file(path, a.p ? a.p : (const uint8_t*) "", a.n, err);
	snprintf(rel, sizeof rel, "%s/groups.tsv", dir);
	if (rc == DM_OK && (rc = dm_path(path, sizeof path, rel)) == DM_OK)
		rc = dm_write_file(path, b.p ? b.p : (const uint8_t*) "", b.n, err);
	snprintf(rel, sizeof rel, "%s/domains.tsv", dir);
	if (rc == DM_OK && (rc = dm_path(path, sizeof path, rel)) == DM_OK)
		rc = dm_write_file(path, dmn.p ? dmn.p : (const uint8_t*) "", dmn.n, err);
	dm_buf_free(&a);
	dm_buf_free(&b);
	dm_buf_free(&dmn);
	if (rc == DM_OK && !synthetic) {
		dm_buf m = {0};
		dm_db_each(
			db, "SELECT id FROM families WHERE mixed=1 AND merged_into IS NULL ORDER BY id", "",
			mixed_cb, &m
		);
		if ((rc = dm_path(path, sizeof path, "keep/mixed_families.txt")) == DM_OK)
			rc = dm_write_file(path, m.p ? m.p : (const uint8_t*) "", m.n, err);
		dm_buf_free(&m);
	}
	return rc;
}

int dm_analysis_inputs(dm_db* db, dm_error* err) {
	return analysis_inputs(db, 0, err);
}

int dm_analysis_inputs_synthetic(dm_db* db, dm_error* err) {
	return analysis_inputs(db, 1, err);
}

// #endregion

// #region cover pass

// a spool file becomes reapable only when the R2 object that holds its content is verified
// and no pending job still needs the file. A fetched artifact is covered once its extraction
// finished and every binary taken from it sits in a verified pack (at once when it gave none);
// 'none:no-binaries' marks the second case so safe_unlink's registry rule accepts it
void dm_cover_pass(dm_db* db) {
	dm_db_run(
		db,
		"UPDATE spool_files SET uploaded=1,"
		" r2_key=(SELECT s.r2_key FROM binaries b JOIN shards s ON s.id=b.pack WHERE "
		"b.id=spool_files.owner_id),"
		" md5=(SELECT s.md5 FROM binaries b JOIN shards s ON s.id=b.pack WHERE "
		"b.id=spool_files.owner_id)"
		" WHERE owner_kind='binary' AND uploaded=0 AND reaped=0"
		" AND EXISTS (SELECT 1 FROM binaries b JOIN shards s ON s.id=b.pack WHERE "
		"b.id=spool_files.owner_id"
		"  AND s.status='uploaded' AND s.md5 IS NOT NULL AND s.md5<>'')"
		" AND NOT EXISTS (SELECT 1 FROM jobs j WHERE j.ref=spool_files.owner_id"
		"  AND j.stage IN ('static','store','codegen','dyn') AND j.status IN ('pending','running'))"
		" AND NOT EXISTS (SELECT 1 FROM jobs j JOIN snapshots sn ON sn.id=j.ref WHERE"
		"  j.stage IN ('price','snappack') AND sn.binary=spool_files.owner_id AND j.status IN "
		"('pending','running'))",
		""
	);
	dm_db_run(
		db,
		"UPDATE spool_files SET uploaded=1,"
		" r2_key=(SELECT s.r2_key FROM snapshots sn JOIN shards s ON s.id=sn.pack WHERE "
		"sn.id=spool_files.owner_id),"
		" md5=(SELECT s.md5 FROM snapshots sn JOIN shards s ON s.id=sn.pack WHERE "
		"sn.id=spool_files.owner_id)"
		" WHERE owner_kind='snapshot' AND uploaded=0 AND reaped=0"
		" AND EXISTS (SELECT 1 FROM snapshots sn JOIN shards s ON s.id=sn.pack WHERE "
		"sn.id=spool_files.owner_id"
		"  AND s.status='uploaded' AND s.md5 IS NOT NULL AND s.md5<>'')"
		" AND NOT EXISTS (SELECT 1 FROM jobs j WHERE j.ref=spool_files.owner_id"
		"  AND j.stage IN ('price','snappack') AND j.status IN ('pending','running'))"
		" AND NOT EXISTS (SELECT 1 FROM snapshots ch JOIN jobs j ON j.ref=ch.id AND j.stage='price'"
		"  WHERE ch.parent=spool_files.owner_id AND j.status IN ('pending','running'))",
		""
	);
	dm_db_run(
		db,
		"UPDATE spool_files SET uploaded=1,"
		" r2_key=COALESCE((SELECT s.r2_key FROM binary_sources bs JOIN binaries b ON "
		"b.id=bs.binary JOIN shards s ON"
		"  s.id=b.pack WHERE bs.item=spool_files.owner_id ORDER BY bs.binary LIMIT 1), "
		"'none:no-binaries'),"
		" md5=COALESCE((SELECT s.md5 FROM binary_sources bs JOIN binaries b ON b.id=bs.binary JOIN "
		"shards s ON"
		"  s.id=b.pack WHERE bs.item=spool_files.owner_id ORDER BY bs.binary LIMIT 1), 'none')"
		" WHERE owner_kind='item' AND uploaded=0 AND reaped=0"
		" AND EXISTS (SELECT 1 FROM jobs j WHERE j.stage='extract' AND j.ref=spool_files.owner_id "
		"AND j.status='done')"
		" AND NOT EXISTS (SELECT 1 FROM binary_sources bs JOIN binaries b ON b.id=bs.binary"
		"  LEFT JOIN shards s ON s.id=b.pack WHERE bs.item=spool_files.owner_id"
		"  AND (s.status IS NULL OR s.status<>'uploaded' OR s.md5 IS NULL OR s.md5=''))",
		""
	);
	// an extraction tree is never read again once extract has finished: its binaries are copied to
	// spool/bin and a retry extracts the artifact into a fresh directory. Waiting for the bin pack
	// held 19.6 GB of pyodide trees past the spool cap. The artifact itself keeps the rule above
	dm_db_run(
		db,
		"UPDATE spool_files SET uploaded=1, r2_key='none:extraction-tree', md5='none'"
		" WHERE owner_kind='item' AND uploaded=0 AND reaped=0"
		" AND EXISTS (SELECT 1 FROM jobs j WHERE j.stage='extract' AND j.ref=spool_files.owner_id "
		"AND"
		"  (j.status='failed' OR (j.status='done' AND"
		"   (SELECT artifact_path FROM items WHERE id=spool_files.owner_id) IS NOT NULL)))"
		" AND path<>COALESCE((SELECT artifact_path FROM items WHERE id=spool_files.owner_id),'')",
		""
	);
	dm_cover_local(db, COVER_LOCAL_BUDGET);
}

typedef struct lcand {
	char path[PATH_MAX], pack[PATH_MAX], key[256], md5[40];
	int64_t off, clen;
} lcand;

typedef struct lcands {
	lcand* v;
	size_t n, cap;
} lcands;

static int lcand_cb(void* u, sqlite3_stmt* st) {
	lcands* a = u;
	if (a->n == a->cap) {
		size_t nc = a->cap ? a->cap * 2 : 64;
		lcand* nv = realloc(a->v, nc * sizeof *nv);
		if (!nv) return 1;
		a->v = nv;
		a->cap = nc;
	}
	lcand* c = &a->v[a->n++];
	snprintf(c->path, sizeof c->path, "%s", (const char*) sqlite3_column_text(st, 0));
	snprintf(c->pack, sizeof c->pack, "%s", (const char*) sqlite3_column_text(st, 1));
	snprintf(c->key, sizeof c->key, "%s", (const char*) sqlite3_column_text(st, 2));
	snprintf(c->md5, sizeof c->md5, "%s", (const char*) sqlite3_column_text(st, 3));
	c->off = sqlite3_column_int64(st, 4);
	c->clen = sqlite3_column_int64(st, 5);
	return 0;
}

// the frame's content from the local pack only, compared with the snapshot file byte for byte
static int frame_matches(const lcand* c) {
	dm_buf frame = {0}, body = {0}, raw = {0};
	dm_error e = {0};
	int ok = 0, fd = open(c->pack, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return 0;
	uint8_t* p = malloc((size_t) c->clen);
	if (p && pread(fd, p, (size_t) c->clen, (off_t) c->off) == (ssize_t) c->clen &&
		dm_buf_put(&frame, p, (size_t) c->clen) == DM_OK && unframe(&frame, &body, &e) == DM_OK &&
		dm_read_file(c->path, &raw, (size_t) 1 << 30, &e) == DM_OK)
		ok = raw.n == body.n && memcmp(raw.p, body.p, raw.n) == 0;
	free(p);
	close(fd);
	dm_buf_free(&frame);
	dm_buf_free(&body);
	dm_buf_free(&raw);
	return ok;
}

// a snapshot whose pack is sealed on local disk but not yet uploaded becomes reapable once its
// frame reads back from that pack byte for byte: the uplink (about 5 MB/s) left 132 GiB of packed
// snapshots in the spool. The pack itself still waits for its upload before reap
int dm_cover_local(dm_db* db, int64_t budget) {
	lcands a = {0};
	dm_db_each(
		db,
		// a sealed pack has no md5 until it uploads; the byte-for-byte frame check stands in for it
		"SELECT f.path, s.path, s.r2_key, 'local-verified', sn.pack_off, sn.pack_clen FROM "
		"spool_files f"
		" JOIN snapshots sn ON sn.id=f.owner_id JOIN shards s ON s.id=sn.pack"
		" WHERE f.owner_kind='snapshot' AND f.uploaded=0 AND f.reaped=0 AND s.status='sealed'"
		" AND s.path IS NOT NULL AND s.r2_key IS NOT NULL"
		" AND sn.pack_off IS NOT NULL AND sn.pack_clen>0"
		" AND NOT EXISTS (SELECT 1 FROM jobs j WHERE j.ref=f.owner_id"
		"  AND j.stage IN ('price','snappack') AND j.status IN ('pending','running'))"
		" AND NOT EXISTS (SELECT 1 FROM snapshots ch JOIN jobs j ON j.ref=ch.id AND j.stage='price'"
		"  WHERE ch.parent=f.owner_id AND j.status IN ('pending','running'))"
		" ORDER BY f.created LIMIT 512",
		"", lcand_cb, &a
	);
	int covered = 0;
	int64_t used = 0;
	for (size_t i = 0; i < a.n && used < budget; i++) {
		struct stat st;
		if (stat(a.v[i].path, &st) != 0) continue;
		used += st.st_size;
		if (!frame_matches(&a.v[i])) {
			dm_log(
				DM_LOG_WARN,
				"local cover: %s does not match its frame in %s; left for the upload rule",
				a.v[i].path, a.v[i].pack
			);
			continue;
		}
		char key[300];
		snprintf(key, sizeof key, "local:%s", a.v[i].key);
		if (dm_db_run(
				db,
				"UPDATE spool_files SET uploaded=1, r2_key=?, md5=? WHERE path=? AND uploaded=0"
				" AND reaped=0",
				"sss", key, a.v[i].md5, a.v[i].path
			) == DM_OK)
			covered++;
	}
	free(a.v);
	if (covered)
		dm_log(
			DM_LOG_INFO, "local cover: %d packed snapshots verified against sealed packs", covered
		);
	return covered;
}

// #endregion

// #region m13

// direct-access plans (M13) for one priced snapshot or instantiate image: every page of its base
// rows file, written to keep/m13/<rows dir>/<snapshot>.bin and buffered as an m13 shard
static int run_m13(dm_sched* s, dm_db* db, dm_job* j, dm_error* err) {
	(void) s;
	snaprow r;
	memset(&r, 0, sizeof r);
	dm_db_each(
		db,
		"SELECT sn.binary, sn.path, COALESCE(sn.parent,0), COALESCE(b.family,0), "
		"COALESCE(b.split,0),"
		" b.sha256, COALESCE(b.validation,0) OR COALESCE(sn.validation,0), b.domain='synthetic',"
		" COALESCE(b.size,0), COALESCE(sn.ladder,0) FROM snapshots sn JOIN binaries b ON "
		"b.id=sn.binary"
		" WHERE sn.id=?",
		"l", snap_cb, &r, j->ref
	);
	if (!r.bin) return dm_err_set(err, DM_EINVAL, "snapshot %lld not found", (long long) j->ref);
	if (r.synthetic) return DM_OK;
	int is_init = r.ladder == DM_LADDER_INIT;
	int capture = r.ladder == DM_LADDER_CAPTURE;
	if (capture) r.validation = 0;
	if (is_init && r.no_module)
		return dm_err_set(
			err, DM_EINVAL, "snapshot %lld: an instantiate image needs its module",
			(long long) j->ref
		);
	if (!is_init && !dm_snapshot_path_ok(r.path))
		return dm_err_set(
			err, DM_EREFUSE, "snapshot %lld is outside ROOT: %s", (long long) j->ref, r.path
		);
	const char* sub = is_init        ? (r.validation ? "init-rows-validation" : "init-rows")
					  : capture      ? "rows-capture"
					  : r.validation ? "rows-validation"
									 : "rows";
	char rowp[PATH_MAX], outd[PATH_MAX], outp[PATH_MAX];
	snprintf(rowp, sizeof rowp, "%s/keep/%s/%lld.bin", dm_root(), sub, (long long) j->ref);
	snprintf(outd, sizeof outd, "%s/keep/m13/%s", dm_root(), sub);
	snprintf(outp, sizeof outp, "%s/%lld.bin", outd, (long long) j->ref);
	dm_buf rb = {0};
	int rc = dm_read_file(rowp, &rb, (size_t) 1 << 31, err);
	if (rc) return rc;
	uint32_t w[4] = {0};
	if (rb.n >= 24) memcpy(w, rb.p + 8, sizeof w);
	size_t have = rb.n >= 24 ? (rb.n - 24) / sizeof(dm_row) : 0;
	size_t nrows = w[3] ? w[3] : have;
	if (rb.n < 24 || memcmp(rb.p, "DMROWS01", 8) || w[1] != DM_SCHEMA || w[2] != sizeof(dm_row) ||
		nrows > have) {
		dm_buf_free(&rb);
		return dm_err_set(
			err, DM_EINVAL, "%s is not a complete schema %d rows file", rowp, DM_SCHEMA
		);
	}
	dm_buf bytes = {0};
	dm_static* st = NULL;
	dm_mem cur = {0}, img = {0};
	dm_alloc_map amap;
	memset(&amap, 0, sizeof amap);
	int have_cur = 0, have_img = 0, have_map = 0;
	if (!r.no_module) {
		rc = dm_binary_load(db, r.bin, &bytes, err);
		if (rc == DM_OK) rc = dm_static_analyze(bytes.p, bytes.n, &st, err);
		if (rc == DM_OK && is_init) {
			rc = dm_static_init_image(bytes.p, bytes.n, st, &img, err);
			have_img = rc == DM_OK;
		}
	}
	if (rc == DM_OK) {
		if (!is_init) rc = dm_snapshot_restore(db, j->ref, r.path, err);
		if (rc == DM_OK)
			rc = is_init ? dm_init_image_trim(&img, dm_init_extent(st), &cur, err)
						 : dm_snapshot_load(r.path, &cur, err);
		have_cur = rc == DM_OK;
	}
	if (rc == DM_OK && !is_init && st) {
		dm_error ae;
		have_map = dm_alloc_recognize_snapshot(r.path, &cur, st, &amap, &ae) == DM_OK;
	}
	dm_m13_rec* recs = NULL;
	dm_m13_stats ms;
	memset(&ms, 0, sizeof ms);
	if (rc == DM_OK) {
		recs = malloc((nrows ? nrows : 1) * sizeof *recs);
		if (!recs) rc = dm_err_set(err, DM_ENOMEM, "m13: out of memory");
	}
	if (rc == DM_OK)
		rc = dm_m13_snapshot(
			&cur, have_map ? &amap : NULL, (const dm_row*) (rb.p + 24), nrows,
			r.validation || capture ? 1 : 16, recs, &ms, err
		);
	dm_buf file = {0}, tsv = {0};
	if (rc == DM_OK) {
		uint32_t h[4] = {
			DM_M13_VERSION, (uint32_t) sizeof(dm_m13_rec), (uint32_t) nrows, (uint32_t) nrows
		};
		rc = dm_buf_put(&file, "DMM13R01", 8);
		if (!rc) rc = dm_buf_put(&file, h, sizeof h);
		if (!rc && nrows) rc = dm_buf_put(&file, recs, nrows * sizeof *recs);
		if (!rc) rc = dm_mkdir_p(outd, err);
		if (!rc) rc = dm_write_file(outp, file.p, file.n, err);
		for (size_t i = 0; rc == DM_OK && i < nrows; i++) {
			const dm_m13_rec* x = &recs[i];
			dm_buf_printf(
				&tsv, "%lld\t%lld\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\n", (long long) r.bin,
				(long long) j->ref, x->page, x->cost[0], x->cost[1], x->cost[2], x->cost[3],
				x->w[0], x->w[1], x->w[2], x->w[3]
			);
		}
	}
	free(recs);
	dm_buf_free(&file);
	dm_buf_free(&rb);
	if (have_map) dm_alloc_map_free(&amap);
	if (have_cur) dm_mem_free(&cur);
	if (have_img) dm_mem_free(&img);
	if (st) dm_static_free(st);
	dm_buf_free(&bytes);
	if (rc != DM_OK) {
		dm_buf_free(&tsv);
		return rc;
	}
	if (ms.verify_failures)
		dm_db_event(
			db, "warn", "m13: snapshot %lld: %llu of %llu direct-access round trips failed",
			(long long) j->ref, (unsigned long long) ms.verify_failures,
			(unsigned long long) ms.verified
		);
	dm_ack ack = {"jobs", j->id, {0}};
	snprintf(ack.owner, sizeof ack.owner, "%s", j->owner);
	rc = dm_shard_put("m13", tsv.p ? tsv.p : (const uint8_t*) "", tsv.n, (int64_t) nrows, &ack);
	dm_buf_free(&tsv);
	if (rc) return dm_err_set(err, rc, "cannot buffer the m13 rows");
	j->deferred = 1;
	return DM_OK;
}

// #endregion

// #region m13 access profile

// one instrumented run per binary (M13 access profile): the module rewritten to count reads and
// writes per page into an added memory (instr.c), run up the fuel ladder on the input of its best
// dyn run; the deepest coredump gives memory 0 and the counters, which dm_m13_profile joins into
// keep/m13/profile/<binary>.json. The rewritten module and the coredumps are scratch for reap
static int run_profile(dm_sched* s, dm_db* db, dm_job* j, dm_error* err) {
	const dm_cfg* cfg = dm_sched_cfg(s);
	int run = dm_sched_run_id(s);
	char path[PATH_MAX];
	int rc = ensure_binary_file(db, j->ref, path, sizeof path, err);
	if (rc) return rc;
	char* input = db_text(
		db,
		"SELECT input FROM runs_dyn WHERE binary=? ORDER BY COALESCE(q,0) DESC,"
		" COALESCE(fuel_lo,0) DESC, id LIMIT 1",
		j->ref
	);
	if (!input)
		return dm_err_set(
			err, DM_EINVAL, "binary %lld has no dyn run to profile", (long long) j->ref
		);
	int64_t family =
		dm_db_i64(db, 0, "SELECT COALESCE(family,0) FROM binaries WHERE id=?", "l", j->ref);
	dm_buf mod = {0}, ins = {0}, js = {0};
	dm_instr_info info;
	memset(&info, 0, sizeof info);
	dm_dyn_result res;
	memset(&res, 0, sizeof res);
	dm_mem m0 = {0}, cm = {0}, img = {0};
	dm_static* st = NULL;
	dm_alloc_map amap;
	memset(&amap, 0, sizeof amap);
	int have_m0 = 0, have_cm = 0, have_img = 0, have_map = 0;
	uint64_t need = 0;
	char dir[PATH_MAX], ipath[PATH_MAX], name[48];
	rc = dm_read_file(path, &mod, (size_t) 1 << 30, err);
	if (!rc) rc = dm_wasm_instrument_access(mod.p, mod.n, &ins, &info, err);
	// the instrumented module would pass a runtime limit (a body over 7,654,321 bytes); a retry
	// cannot help
	if (rc == DM_ELIMIT) rc = DM_EDISCARD;
	// a module the rewriter refuses (WasmGC, memory64, no memory) fails this job, not the stage
	if (rc == DM_ENOTSUP && strcmp(err->msg, "not built yet")) rc = DM_EINVAL;
	// a fresh directory per attempt: a retry never writes over files the registry already knows
	snprintf(name, sizeof name, "profile-%lld", (long long) dm_now());
	if (!rc && run_dir(dir, sizeof dir, "snap", run, j->ref, name))
		rc = dm_err_set(err, DM_EIO, "cannot create the profile directory");
	if (!rc) {
		snprintf(ipath, sizeof ipath, "%s/instrumented.wasm", dir);
		rc = dm_write_file(ipath, ins.p, ins.n, err);
		if (!rc) dm_spool_register(db, ipath, "profile", j->ref, NULL);
	}
	if (!rc) {
		char wasmtime[PATH_MAX];
		const char* home = getenv("HOME");
		snprintf(wasmtime, sizeof wasmtime, "%s/.wasmtime/bin/wasmtime", home ? home : "");
		dm_dyn_cfg dc = {
			.wasmtime = wasmtime,
			.docker = "docker",
			.image = "ubuntu:24.04",
			.out_dir = dir,
			.timeout_s = 30,
			.max_memory = 1ULL << 30,
			.fuel_lo_log2 = 20,
			.fuel_hi_log2 = 34,
			.growth_steps = 0
		};
		rc = dm_dyn_run(&dc, ipath, input, &res, err);
		if (rc == DM_ENOTSUP && strcmp(err->msg, "not built yet")) rc = DM_EINVAL;
	}
	for (size_t i = 0; i < res.nsnaps; i++)
		dm_spool_register(db, res.snaps[i].path, "profile", j->ref, NULL);
	const dm_snap_info* deep = NULL;
	for (size_t i = 0; i < res.nsnaps; i++)
		if (res.snaps[i].ladder == 0 && (!deep || res.snaps[i].fuel > deep->fuel))
			deep = &res.snaps[i];
	if (!rc && !deep)
		rc = dm_err_set(
			err, DM_ESUB, "the instrumented run left no fuel-ladder coredump%s%s",
			res.note[0] ? ": " : "", res.note
		);
	if (!rc) {
		rc = dm_coredump_load_mem(deep->path, 0, &m0, err);
		have_m0 = rc == DM_OK;
	}
	if (!rc) {
		rc = dm_coredump_load_mem(deep->path, info.counter_mem, &cm, err);
		have_cm = rc == DM_OK;
	}
	if (!rc) {
		dm_error e;
		if (dm_static_analyze(mod.p, mod.n, &st, &e) == DM_OK) {
			have_img = dm_static_init_image(mod.p, mod.n, st, &img, &e) == DM_OK;
			have_map = dm_alloc_recognize_snapshot(deep->path, &m0, st, &amap, &e) == DM_OK;
		}
		need = price_mem_need(&m0, NULL, have_img ? &img : NULL);
		price_mem_acquire(need, (uint64_t) cfg->mem_cap * 5 / 8);
		dm_m13_profile_in pin = {
			.bin_id = (uint64_t) j->ref,
			.family = (uint32_t) family,
			.input = input,
			.fuel = deep->fuel,
			.mem0 = &m0,
			.counters = &cm,
			.module_img = have_img ? &img : NULL,
			.live = have_map ? &amap : NULL,
			.nsites = info.nsites,
			.skipped_sites = info.skipped
		};
		rc = dm_m13_profile(&pin, &js, err);
	}
	if (!rc) {
		char pd[PATH_MAX], pp[PATH_MAX];
		snprintf(pd, sizeof pd, "%s/keep/m13/profile", dm_root());
		snprintf(pp, sizeof pp, "%s/%lld.json", pd, (long long) j->ref);
		rc = dm_mkdir_p(pd, err);
		if (!rc) rc = dm_write_file(pp, js.p, js.n, err);
	}
	// scratch either way: a retry instruments and runs again in a new directory
	dm_db_run(
		db,
		"UPDATE spool_files SET uploaded=1, r2_key='none:profile-scratch', md5='none'"
		" WHERE owner_kind='profile' AND owner_id=? AND uploaded=0 AND reaped=0",
		"l", j->ref
	);
	if (need) price_mem_release(need);
	if (have_map) dm_alloc_map_free(&amap);
	if (have_img) dm_mem_free(&img);
	if (have_m0) dm_mem_free(&m0);
	if (have_cm) dm_mem_free(&cm);
	if (st) dm_static_free(st);
	dm_dyn_result_free(&res);
	dm_instr_info_free(&info);
	dm_buf_free(&mod);
	dm_buf_free(&ins);
	free(input);
	if (rc) {
		dm_buf_free(&js);
		return rc;
	}
	dm_ack ack = {"jobs", j->id, {0}};
	snprintf(ack.owner, sizeof ack.owner, "%s", j->owner);
	rc = dm_shard_put("m13-profile", js.p, js.n, 1, &ack);
	dm_buf_free(&js);
	if (rc) return dm_err_set(err, rc, "cannot buffer the profile");
	j->deferred = 1;
	return DM_OK;
}

// #endregion

// #region registration

#ifndef DM_TEST
static const char* const stage_list[] = {"resolve", "fetch",    "extract", "static", "store",
										 "codegen", "hydrate",  "adapt",   "dyn",    "profile",
										 "price",   "snappack", "m13",     "alloc",  "upload"};
#endif

#ifdef DM_TEST
static const char* const stage_list_t[] = {"resolve", "fetch",   "extract", "static",
										   "store",   "codegen", "hydrate", "adapt",
										   "dyn",     "profile", "price",   "snappack",
										   "m13",     "alloc",   "upload",  "testsleep"};
#endif

int dm_stage_names(const char* const** names) {
#ifdef DM_TEST
	*names = stage_list_t;
	return (int) (sizeof stage_list_t / sizeof stage_list_t[0]);
#else
	*names = stage_list;
	return (int) (sizeof stage_list / sizeof stage_list[0]);
#endif
}

#ifdef DM_TEST
static int run_testsleep(dm_sched* s, dm_db* db, dm_job* j, dm_error* err) {
	(void) s, (void) db, (void) err;
	for (int64_t i = 0; i < (j->ref % 1000) * 10; i++) {
		struct timespec ts = {0, 100 * 1000 * 1000};
		nanosleep(&ts, NULL);
	}
	return DM_OK;
}
#endif

void dm_stages_register(dm_sched* s) {
	const dm_stage list[] = {
		{"upload", DM_SLOT_UPLOAD, 0, 0, 0, "shards", "sealed", NULL, NULL, run_upload, NULL, NULL},
		{"snappack", DM_SLOT_CPU, 0, DM_PAUSE_CPU, 1, "jobs", "pending", NULL, NULL, run_snappack,
		 NULL, NULL},
		// after snappack so packing (and with it reap) never waits on M13; m13_parallel at a time
		{"m13", DM_SLOT_CPU, 0, DM_PAUSE_CPU, 1, "jobs", "pending", NULL, NULL, run_m13, NULL,
		 NULL},
		{"alloc", DM_SLOT_CPU, 0, DM_PAUSE_CPU, 1, "jobs", "pending", NULL, NULL, dm_alloc_run,
		 NULL, NULL},
		{"price", DM_SLOT_CPU, 0, DM_PAUSE_CPU, 0, "jobs", "pending", NULL, claim_price, run_price,
		 NULL, NULL},
		// adapter execution context (npm installs) before adapt; network, so the net governor
		// pauses it
		{"hydrate", DM_SLOT_FETCH, 0, DM_PAUSE_FETCH, 1, "jobs", "pending", NULL, NULL,
		 dm_hydrate_run, NULL, NULL},
		// adapter workloads, by research priority; ahead of profile and dyn on the dyn slots
		{"adapt", DM_SLOT_DYN, 1, DM_PAUSE_DYN, 0, "jobs", "pending", NULL, dm_adapt_claim,
		 dm_adapt_run, NULL, NULL},
		// M13 access profiles, one at a time; before dyn because they share the dyn slots and a dyn
		// backlog took every slot each tick, so retried profiles never ran (2026-11-26)
		{"profile", DM_SLOT_DYN, 1, DM_PAUSE_DYN, 1, "jobs", "pending", NULL, NULL, run_profile,
		 NULL, NULL},
		{"dyn", DM_SLOT_DYN, 1, DM_PAUSE_DYN, 0, "jobs", "pending", NULL, dm_claim_dyn, run_dyn,
		 NULL, NULL},
		{"codegen", DM_SLOT_CPU, 0, DM_PAUSE_CPU, 2, "jobs", "pending", NULL, NULL, run_codegen,
		 NULL, NULL},
		{"store", DM_SLOT_CPU, 0, DM_PAUSE_CPU, 2, "jobs", "pending", NULL, NULL, run_store, NULL,
		 NULL},
		{"static", DM_SLOT_CPU, 0, DM_PAUSE_CPU, 0, "jobs", "pending", NULL, NULL, run_static, NULL,
		 NULL},
		{"extract", DM_SLOT_CPU, 0, DM_PAUSE_CPU, 2, "jobs", "pending", NULL, NULL, run_extract,
		 NULL, NULL},
		// resolve before fetch: they share the fetch slots, and a fetch backlog took every slot
		// each tick, so sources such as wasmer stayed unresolved for the first 12 hours of run 1
		{"resolve", DM_SLOT_FETCH, 0, DM_PAUSE_FETCH, 1, "sources", "pending",
		 "disabled=0 AND tier<=COALESCE((SELECT CAST(v AS INTEGER) FROM control WHERE "
		 "k='tier_max'),1)",
		 NULL, run_resolve, NULL, NULL},
		{"fetch", DM_SLOT_FETCH, 0, DM_PAUSE_FETCH, 0, "items", "pending", NULL, claim_fetch,
		 run_fetch, NULL, NULL},
#ifdef DM_TEST
		{"testsleep", DM_SLOT_CPU, 0, 0, 0, "jobs", "pending", NULL, NULL, run_testsleep, NULL,
		 NULL},
#endif
	};
	for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) dm_sched_register(s, &list[i]);
}

// #endregion

const char* dm_readme_text(void) {
	return "# derived-memory engine output\n\n"
		   "Schema version 1. Everything below `derived/v1/` was written by the derived-memory "
		   "engine; every\n"
		   "number in it traces to a measurement the engine made.\n\n"
		   "## Layout\n\n"
		   "- `bin/pack-NNNNNN.zst` and `bin/pack-NNNNNN.idx.tsv.zst`: independent zstd frames, "
		   "one per\n"
		   "  binary; the index lists sha256, offset, compressed length, length, first source, "
		   "toolchain.\n"
		   "  A reader fetches one frame with an HTTP Range GET and decompresses it alone.\n"
		   "- `runs/<run>/static/shard-NNNNNN.ndjson.zst`: one static record per binary.\n"
		   "- `runs/<run>/codegen/shard-NNNNNN.ndjson.zst`: V8 code-size records.\n"
		   "- `runs/<run>/dyn/shard-NNNNNN.ndjson.zst`: one record per dynamic run.\n"
		   "- `runs/<run>/snap/pack-NNNNNN.zst`: coredumps, one frame each, with an index.\n"
		   "- `runs/<run>/rows/shard-NNNNNN.tsv.zst`: priced page rows; the first line names the "
		   "columns.\n"
		   "- `runs/<run>/rows-validation/` and `runs/<run>/rows-synthetic/`: the same row format "
		   "for the user's\n"
		   "  own validation modules and for generated known-answer modules; never mixed into "
		   "`rows/`.\n"
		   "- `runs/<run>/m13/shard-NNNNNN.tsv.zst`: M13 direct-access plans, one line per priced "
		   "page.\n"
		   "- `runs/<run>/m13-profile/shard-NNNNNN.ndjson.zst`: M13 access profiles, one per "
		   "profiled binary.\n"
		   "- `runs/<run>/samples/pack-NNNNNN.zst`: discovery samples, 16,416 bytes each; every "
		   "sample the\n"
		   "  per-family reservoir admitted, so a later-evicted sample can appear here.\n"
		   "- `runs/<run>/corpus/<id>.<sha8>.yaml`: the corpus files as added.\n"
		   "- `runs/<run>/reports/<utc>/`: status, analysis and interim report snapshots.\n"
		   "- `runs/<run>/checkpoints/<h>h/`: at 6, 24, 72 and 168 hours of daemon uptime, the "
		   "checkpoint report\n"
		   "  (`checkpoint.json`) and the frozen catalog candidate and selector (`catalog.json`, "
		   "`selector.*`).\n"
		   "- `runs/<run>/state/engine-<utc>.db.zst`: the engine database on archive.\n"
		   "- `manifests/<run>/<kind>-NNNNNN.json`: sha256, size, counts, schema and engine "
		   "version per object.\n\n"
		   "Shards are concatenated zstd frames, so `zstd -d` reads a complete file at any "
		   "point.\n";
}
