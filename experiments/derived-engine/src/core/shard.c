#include "shard.h"
#include "../../vendor/zstd/lib/zstd.h"
#include "io.h"
#include "log.h"
#include "safeio.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct kdef {
	const char *name, *dir, *prefix, *ext, *header;
	int per_run, pack;
} kdef;

static const kdef kinds[] = {
	{"static", "static", "shard", ".ndjson.zst", NULL, 1, 0},
	{"codegen", "codegen", "shard", ".ndjson.zst", NULL, 1, 0},
	{"dyn", "dyn", "shard", ".ndjson.zst", NULL, 1, 0},
	{"rows", "rows", "shard", ".tsv.zst", DM_ROWS_HEADER, 1, 0},
	{"samples", "samples", "pack", ".zst", NULL, 1, 0},
	{"rows-validation", "rows-validation", "shard", ".tsv.zst", DM_ROWS_HEADER, 1, 0},
	{"rows-synthetic", "rows-synthetic", "shard", ".tsv.zst", DM_ROWS_HEADER, 1, 0},
	{"rows-capture", "rows-capture", "shard", ".tsv.zst", DM_ROWS_HEADER, 1, 0},
	{"m13", "m13", "shard", ".tsv.zst",
	 "bin_id\tsnap\tpage\tc_affine\tc_quad\tc_period\tc_xori"
	 "\tw_affine\tw_quad\tw_period\tw_xori\n",
	 1, 0},
	{"m13-profile", "m13-profile", "shard", ".ndjson.zst", NULL, 1, 0},
	{"bin", "bin", "pack", ".zst", NULL, 0, 1},
	{"snap", "snap", "pack", ".zst", NULL, 1, 1},
};
#define NK (int) (sizeof kinds / sizeof kinds[0])
#define NSTREAM 10

typedef struct kstate {
	dm_buf buf;
	int64_t rows;
	dm_ack* acks;
	size_t nacks, capacks;
	int fd;
	int64_t shard_id, bytes, nrows, opened;
	char path[600], part[620];
} kstate;

static kstate ks[NSTREAM];
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t room = PTHREAD_COND_INITIALIZER;
static size_t buffered;

static int kind_index(const char* name) {
	for (int i = 0; i < NK; i++)
		if (strcmp(kinds[i].name, name) == 0) return i;
	return -1;
}

static void make_key(const kdef* k, int run, int seq, char* out, size_t n) {
	if (k->per_run)
		snprintf(out, n, "derived/v1/runs/%d/%s/%s-%06d%s", run, k->dir, k->prefix, seq, k->ext);
	else
		snprintf(out, n, "derived/v1/%s/%s-%06d%s", k->dir, k->prefix, seq, k->ext);
}

static int next_seq(dm_db* db, const char* kind, int run, int per_run) {
	if (per_run)
		return (int) dm_db_i64(
			db, 1, "SELECT COALESCE(MAX(seq),0)+1 FROM shards WHERE kind=? AND run=?", "si", kind,
			run
		);
	return (int) dm_db_i64(
		db, 1, "SELECT COALESCE(MAX(seq),0)+1 FROM shards WHERE kind=?", "s", kind
	);
}

// #region buffered shards

int dm_shard_put(const char* kind, const void* p, size_t n, int64_t rows, const dm_ack* ack) {
	int k = kind_index(kind);
	if (k < 0 || k >= NSTREAM) return DM_EINVAL;
	pthread_mutex_lock(&mu);
	while (buffered > (64u << 20)) pthread_cond_wait(&room, &mu);
	kstate* s = &ks[k];
	int rc = dm_buf_put(&s->buf, p, n);
	if (rc == DM_OK && ack) {
		if (s->nacks == s->capacks) {
			size_t cap = s->capacks ? s->capacks * 2 : 64;
			dm_ack* a = realloc(s->acks, cap * sizeof *a);
			if (!a)
				rc = DM_ENOMEM;
			else
				s->acks = a, s->capacks = cap;
		}
		if (rc == DM_OK) s->acks[s->nacks++] = *ack;
	}
	if (rc == DM_OK) {
		s->rows += rows;
		buffered += n;
	}
	pthread_mutex_unlock(&mu);
	return rc;
}

size_t dm_shard_buffered(void) {
	pthread_mutex_lock(&mu);
	size_t n = buffered;
	pthread_mutex_unlock(&mu);
	return n;
}

static int write_all(int fd, const void* p, size_t n) {
	const uint8_t* q = p;
	while (n) {
		ssize_t w = write(fd, q, n);
		if (w < 0 && errno == EINTR) continue;
		if (w < 0) return -1;
		q += w;
		n -= (size_t) w;
	}
	return 0;
}

static int append_frame(kstate* s, const void* p, size_t n) {
	size_t bound = ZSTD_compressBound(n);
	uint8_t* dst = malloc(bound);
	if (!dst) return DM_ENOMEM;
	size_t c = ZSTD_compress(dst, bound, p, n, 3);
	int rc = DM_OK;
	if (ZSTD_isError(c) || write_all(s->fd, dst, c) != 0)
		rc = DM_EIO;
	else
		s->bytes += (int64_t) c;
	free(dst);
	return rc;
}

static int stream_open(dm_db* db, const kdef* k, kstate* s, int run) {
	int seq = next_seq(db, k->name, run, 1);
	char key[300];
	make_key(k, run, seq, key, sizeof key);
	snprintf(
		s->path, sizeof s->path, "%s/out/%s-%d-%06d%s", dm_spool_root(), k->name, run, seq, k->ext
	);
	snprintf(s->part, sizeof s->part, "%s.part", s->path);
	s->fd = open(s->part, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0664);
	if (s->fd < 0) return DM_EIO;
	s->bytes = 0;
	s->nrows = 0;
	s->opened = dm_now();
	if (dm_db_run(
			db,
			"INSERT INTO shards(kind, path, status, rows, bytes, r2_key, run, seq, created)"
			" VALUES(?,?,'open',0,0,?,?,?,?)",
			"sssiil", k->name, s->path, key, run, seq, dm_now()
		) != DM_OK) {
		close(s->fd);
		s->fd = -1;
		return DM_EIO;
	}
	s->shard_id = dm_db_last_id(db);
	if (k->header && append_frame(s, k->header, strlen(k->header))) return DM_EIO;
	return DM_OK;
}

static void stream_seal(dm_db* db, kstate* s) {
	dm_error e;
	fsync(s->fd);
	close(s->fd);
	s->fd = -1;
	if (rename(s->part, s->path) != 0) {
		dm_log(DM_LOG_ERROR, "seal rename %s failed: %s", s->part, strerror(errno));
		return;
	}
	struct stat st;
	int64_t size = stat(s->path, &st) == 0 ? (int64_t) st.st_size : s->bytes;
	if (dm_spool_register(db, s->path, "shard", s->shard_id, &e))
		dm_log(DM_LOG_ERROR, "register %s: %s", s->path, e.msg);
	dm_db_run(
		db, "UPDATE shards SET status='sealed', rows=?, bytes=?, path=? WHERE id=?", "llsl",
		s->nrows, size, s->path, s->shard_id
	);
	dm_log(
		DM_LOG_INFO, "sealed shard %s rows=%lld bytes=%lld", s->path, (long long) s->nrows,
		(long long) size
	);
	s->shard_id = 0;
}

static void ack_all(dm_db* db, const dm_cfg* cfg, dm_ack* a, size_t n, const char* err) {
	if (!n) return;
	dm_db_begin(db);
	for (size_t i = 0; i < n; i++) {
		if (!err)
			dm_lease_done(db, a[i].table, a[i].id, a[i].owner, "done");
		else
			dm_lease_fail(db, a[i].table, a[i].id, a[i].owner, "pending", err, cfg->max_attempts);
	}
	dm_db_commit(db);
}

int dm_shard_flush(dm_db* db, const dm_cfg* cfg, int run, int force) {
	for (int i = 0; i < NSTREAM; i++) {
		kstate* s = &ks[i];
		const kdef* k = &kinds[i];
		pthread_mutex_lock(&mu);
		dm_buf data = s->buf;
		dm_ack* acks = s->acks;
		size_t nacks = s->nacks;
		int64_t rows = s->rows;
		memset(&s->buf, 0, sizeof s->buf);
		s->acks = NULL;
		s->nacks = s->capacks = 0;
		s->rows = 0;
		buffered -= data.n;
		pthread_cond_broadcast(&room);
		pthread_mutex_unlock(&mu);

		if (data.n) {
			const char* err = NULL;
			if (s->fd <= 0 && stream_open(db, k, s, run))
				err = "cannot open shard file";
			else if (append_frame(s, data.p, data.n))
				err = "shard write failed";
			if (err)
				dm_log(DM_LOG_ERROR, "%s: %s", k->name, err);
			else {
				s->nrows += rows;
				fsync(s->fd);
				dm_db_run(
					db, "UPDATE shards SET rows=?, bytes=? WHERE id=?", "lll", s->nrows, s->bytes,
					s->shard_id
				);
			}
			ack_all(db, cfg, acks, nacks, err);
		}
		dm_buf_free(&data);
		free(acks);
		if (s->fd > 0 &&
			(force || s->bytes >= cfg->shard_target || dm_now() - s->opened >= cfg->shard_age))
			stream_seal(db, s);
	}
	return DM_OK;
}

// #endregion

// #region packs

typedef struct pstate {
	dm_pack* p;
	int64_t shard_id, rows, opened;
	char path[600];
} pstate;

static pstate ps[2];
static pthread_mutex_t pmu = PTHREAD_MUTEX_INITIALIZER;

static int pidx(const char* kind) {
	return strcmp(kind, "bin") == 0 ? 0 : strcmp(kind, "snap") == 0 ? 1 : -1;
}

static void pack_seal_locked(dm_db* db, pstate* s) {
	dm_error e;
	if (dm_pack_seal(s->p, &e)) {
		dm_log(DM_LOG_ERROR, "pack seal %s: %s", s->path, e.msg);
		dm_db_run(
			db, "UPDATE shards SET status='failed', error=? WHERE id=?", "sl", e.msg, s->shard_id
		);
		s->p = NULL;
		return;
	}
	s->p = NULL;
	if (s->rows == 0) {
		dm_db_run(db, "UPDATE shards SET status='empty' WHERE id=?", "l", s->shard_id);
		return;
	}
	char idx[700];
	snprintf(idx, sizeof idx, "%s.idx.tsv.zst", s->path);
	struct stat st;
	int64_t size = stat(s->path, &st) == 0 ? (int64_t) st.st_size : 0;
	if (dm_spool_register(db, s->path, "shard", s->shard_id, &e))
		dm_log(DM_LOG_ERROR, "register %s: %s", s->path, e.msg);
	if (dm_spool_register(db, idx, "shard", s->shard_id, &e))
		dm_log(DM_LOG_ERROR, "register %s: %s", idx, e.msg);
	dm_db_run(
		db, "UPDATE shards SET status='sealed', rows=?, bytes=?, idx_path=? WHERE id=?", "llsl",
		s->rows, size, idx, s->shard_id
	);
	dm_log(
		DM_LOG_INFO, "sealed pack %s frames=%lld bytes=%lld", s->path, (long long) s->rows,
		(long long) size
	);
}

int dm_pack_put(
	dm_db* db, const dm_cfg* cfg, int run, const char* kind, const char* name, const uint8_t* buf,
	size_t len, const char* extra, int64_t* shard_id, uint64_t* off, uint64_t* clen, dm_error* err
) {
	int pi = pidx(kind);
	if (pi < 0) return dm_err_set(err, DM_EINVAL, "unknown pack kind %s", kind);
	const kdef* k = &kinds[kind_index(kind)];
	pthread_mutex_lock(&pmu);
	pstate* s = &ps[pi];
	int rc = DM_OK;
	if (!s->p) {
		int seq = next_seq(db, kind, run, k->per_run);
		char key[300];
		// a pack file whose shards row was never written (run 1: snap-1-pack-000018) made every
		// later open fail with "File exists"; skip past such files
		for (int tries = 0; tries < 100; tries++, seq++) {
			if (k->per_run)
				snprintf(
					s->path, sizeof s->path, "%s/out/%s-%d-pack-%06d.zst", dm_spool_root(), kind,
					run, seq
				);
			else
				snprintf(
					s->path, sizeof s->path, "%s/out/%s-pack-%06d.zst", dm_spool_root(), kind, seq
				);
			rc = dm_pack_open(s->path, cfg->pack_level, &s->p, err);
			if (rc != DM_EREFUSE) break;
			dm_log(
				DM_LOG_WARN, "pack %s exists without a shards row; trying the next number", s->path
			);
		}
		if (rc == DM_OK) {
			make_key(k, run, seq, key, sizeof key);
			if (dm_db_run(
					db,
					"INSERT INTO shards(kind, path, status, rows, bytes, r2_key, run, seq, created)"
					" VALUES(?,?,'open',0,0,?,?,?,?)",
					"sssiil", kind, s->path, key, run, seq, dm_now()
				) != DM_OK) {
				// without its row the frames would be attributed to whatever dm_db_last_id names
				dm_error se;
				dm_pack_seal(s->p, &se);
				s->p = NULL;
				rc = dm_err_set(err, DM_EIO, "cannot record pack %s", s->path);
			}
			else {
				s->shard_id = dm_db_last_id(db);
				s->rows = 0;
				s->opened = dm_now();
			}
		}
	}
	if (rc == DM_OK) rc = dm_pack_add(s->p, name, buf, len, extra ? extra : "", off, clen, err);
	if (rc == DM_OK) {
		s->rows++;
		*shard_id = s->shard_id;
		if ((int64_t) dm_pack_bytes(s->p) >= cfg->pack_target) pack_seal_locked(db, s);
	}
	pthread_mutex_unlock(&pmu);
	return rc;
}

int dm_pack_tick(dm_db* db, const dm_cfg* cfg, int force) {
	pthread_mutex_lock(&pmu);
	for (int i = 0; i < 2; i++) {
		pstate* s = &ps[i];
		if (s->p && (force || dm_now() - s->opened >= cfg->pack_age)) pack_seal_locked(db, s);
	}
	pthread_mutex_unlock(&pmu);
	return DM_OK;
}

// #endregion

// #region files and recovery

int dm_shard_add_file(
	dm_db* db, const char* kind, int run, const char* path, const char* r2_key, dm_error* err
) {
	int rc = dm_spool_register(db, path, "shard", 0, err);
	if (rc) return rc;
	struct stat st;
	if (stat(path, &st) != 0) return dm_err_set(err, DM_EIO, "stat %s: %s", path, strerror(errno));
	dm_db_run(
		db,
		"INSERT INTO shards(kind, path, status, rows, bytes, r2_key, run, seq, created)"
		" VALUES(?,?,'sealed',1,?,?,?,0,?)",
		"sslsil", kind, path, (int64_t) st.st_size, r2_key, run, dm_now()
	);
	return DM_OK;
}

typedef struct {
	int64_t id;
	char kind[16], path[600];
} openrow;

typedef struct {
	openrow v[256];
	int n;
} openlist;

static int open_cb(void* u, sqlite3_stmt* st) {
	openlist* l = u;
	if (l->n == 256) return 1;
	openrow* r = &l->v[l->n++];
	r->id = sqlite3_column_int64(st, 0);
	snprintf(r->kind, sizeof r->kind, "%s", (const char*) sqlite3_column_text(st, 1));
	snprintf(r->path, sizeof r->path, "%s", (const char*) sqlite3_column_text(st, 2));
	return 0;
}

int dm_shard_recover(dm_db* db) {
	openlist* l = calloc(1, sizeof *l);
	if (!l) return DM_ENOMEM;
	dm_db_each(db, "SELECT id, kind, path FROM shards WHERE status='open'", "", open_cb, l);
	for (int i = 0; i < l->n; i++) {
		openrow* r = &l->v[i];
		int ki = kind_index(r->kind);
		if (ki >= 0 && !kinds[ki].pack) {
			char part[700];
			dm_error e;
			snprintf(part, sizeof part, "%s.part", r->path);
			struct stat st;
			if (stat(part, &st) == 0 && rename(part, r->path) == 0 &&
				dm_spool_register(db, r->path, "shard", r->id, &e) == DM_OK) {
				dm_db_run(
					db, "UPDATE shards SET status='sealed', bytes=? WHERE id=?", "ll",
					(int64_t) st.st_size, r->id
				);
				dm_log(DM_LOG_WARN, "recovered open shard %s", r->path);
				continue;
			}
			dm_db_run(db, "UPDATE shards SET status='abandoned' WHERE id=?", "l", r->id);
			continue;
		}
		dm_db_run(db, "UPDATE shards SET status='abandoned' WHERE id=?", "l", r->id);
		if (strcmp(r->kind, "bin") == 0) {
			dm_db_run(
				db,
				"UPDATE jobs SET status='pending', attempts=0, next_try=0, lease_owner=NULL WHERE"
				" stage='store' AND ref IN (SELECT id FROM binaries WHERE pack=?)",
				"l", r->id
			);
			dm_db_run(
				db, "UPDATE binaries SET pack=NULL, pack_off=NULL, pack_clen=NULL WHERE pack=?",
				"l", r->id
			);
		}
		else if (strcmp(r->kind, "snap") == 0) {
			dm_db_run(
				db,
				"UPDATE jobs SET status='pending', attempts=0, next_try=0, lease_owner=NULL WHERE"
				" stage='snappack' AND ref IN (SELECT id FROM snapshots WHERE pack=?)",
				"l", r->id
			);
			dm_db_run(db, "UPDATE snapshots SET pack=NULL WHERE pack=?", "l", r->id);
		}
		dm_log(DM_LOG_WARN, "abandoned open %s pack %s", r->kind, r->path);
	}
	free(l);
	return DM_OK;
}

// #endregion
