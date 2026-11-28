#include "safeio.h"
#include "log.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef DM_TEST
int dm_test_dev_skew;
void (*dm_test_unlink_hook)(int stage, const char* canon);
	#define UNLINK_HOOK(stage, canon)                                                              \
		do {                                                                                       \
			if (dm_test_unlink_hook) dm_test_unlink_hook(stage, canon);                            \
		} while (0)
#else
	#define UNLINK_HOOK(stage, canon) ((void) 0)
#endif

static char g_root[PATH_MAX], g_spool[PATH_MAX];

// #region root

static int under(const char* p, const char* prefix) {
	size_t n = strlen(prefix);
	if (n == 1 && prefix[0] == '/') return p[0] == '/';
	return strncmp(p, prefix, n) == 0 && (p[n] == '/' || p[n] == 0);
}

int dm_root_init(const char* root, dm_error* err) {
	char real[PATH_MAX];
	if (!root || !realpath(root, real))
		return dm_err_set(
			err, DM_EREFUSE, "ROOT %s does not resolve: %s", root ? root : "(null)", strerror(errno)
		);
	if (!strcmp(real, "/"))
		return dm_err_set(err, DM_EREFUSE, "ROOT must not be the filesystem root");
	static const char* const dirs[] = {"state",      "spool",        "spool/fetch", "spool/bin",
									   "spool/snap", "spool/out",    "spool/tmp",   "keep",
									   "keep/rows",  "keep/samples", "keep/ref",    "keep/import",
									   "logs",       "reports",      "ctl",         NULL};
	snprintf(g_root, sizeof g_root, "%s", real);
	for (int i = 0; dirs[i]; i++) {
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/%s", real, dirs[i]);
		if (mkdir(p, 0775) != 0 && errno != EEXIST)
			return dm_err_set(err, DM_EIO, "mkdir %s: %s", p, strerror(errno));
	}
	char sp[PATH_MAX];
	snprintf(sp, sizeof sp, "%s/spool", real);
	if (!realpath(sp, g_spool) || !under(g_spool, g_root))
		return dm_err_set(err, DM_EREFUSE, "spool root %s escapes ROOT", sp);
	return DM_OK;
}

const char* dm_root(void) {
	return g_root;
}

const char* dm_spool_root(void) {
	return g_spool;
}

int dm_path(char* out, size_t n, const char* rel) {
	int w = snprintf(out, n, "%s/%s", g_root, rel);
	return w < 0 || (size_t) w >= n ? DM_EINVAL : DM_OK;
}

static int real_or_parent(const char* path, char out[PATH_MAX]) {
	if (realpath(path, out)) return 0;
	char tmp[PATH_MAX], dir[PATH_MAX];
	snprintf(tmp, sizeof tmp, "%s", path);
	char* slash = strrchr(tmp, '/');
	if (!slash) return -1;
	const char* base = slash + 1;
	if (slash == tmp)
		snprintf(dir, sizeof dir, "/");
	else {
		*slash = 0;
		if (!realpath(tmp, dir)) return -1;
	}
	int w = snprintf(out, PATH_MAX, "%s%s%s", dir, strcmp(dir, "/") ? "/" : "", base);
	return w < 0 || w >= PATH_MAX ? -1 : 0;
}

int dm_path_inside(const char* root, const char* path) {
	char rr[PATH_MAX], rp[PATH_MAX];
	if (!root || !path || path[0] != '/' || strstr(path, "..")) return 0;
	if (!realpath(root, rr) || real_or_parent(path, rp)) return 0;
	return under(rp, rr);
}

// #endregion

// #region refusals

static int refuse(dm_error* err, const char* path, const char* why) {
	dm_err_set(err, DM_EREFUSE, "%s: %s", why, path);
	dm_logf("reap", DM_LOG_WARN, "refuse %s (%s)", path, why);
	return DM_EREFUSE;
}

static int has_glob(const char* p) {
	for (; *p; p++)
		if (strchr("*?[]{}", *p) || (unsigned char) *p < 32) return 1;
	return 0;
}

static int hard_bad_one(const char* p, const char* home, const char* home_real) {
	if (strcmp(p, "/") == 0) return 1;
	if (home && *home && under(p, home)) return 1;
	if (home_real && *home_real && under(p, home_real)) return 1;
	return 0;
}

// rule 3: hard-coded, checked on the path as given and on where it really points
static int hard_refusal(const char* path, dm_error* err) {
	char home[PATH_MAX] = "", home_real[PATH_MAX] = "";
	const char* h = getenv("HOME");
	if (h)
		snprintf(home, sizeof home, "%s", h);
	else {
		struct passwd pw, *res = NULL;
		char buf[1024];
		if (getpwuid_r(getuid(), &pw, buf, sizeof buf, &res) == 0 && res && pw.pw_dir)
			snprintf(home, sizeof home, "%s", pw.pw_dir);
	}
	if (home[0] && !realpath(home, home_real)) home_real[0] = 0;
	if (hard_bad_one(path, home, home_real)) return refuse(err, path, "hard-coded protected path");
	char rp[PATH_MAX];
	if (real_or_parent(path, rp) == 0 && hard_bad_one(rp, home, home_real))
		return refuse(err, path, "resolves into a protected path");
	return DM_OK;
}

typedef struct {
	char canon[PATH_MAX];
	struct stat st;
	struct stat pst; // the parent directory as the checks saw it
} target;

// rules 2, 4 and 5; canon is realpath(parent) plus the leaf
static int shape_checks(const char* path, target* t, dm_error* err) {
	if (path[0] != '/') return refuse(err, path, "not absolute");
	if (strstr(path, "..")) return refuse(err, path, "contains ..");
	if (has_glob(path)) return refuse(err, path, "contains glob characters");
	if (!g_spool[0]) return refuse(err, path, "engine root not initialised");
	char tmp[PATH_MAX], parent[PATH_MAX];
	snprintf(tmp, sizeof tmp, "%s", path);
	char* slash = strrchr(tmp, '/');
	if (!slash || !slash[1]) return refuse(err, path, "no file name");
	*slash = 0;
	if (!realpath(slash == tmp ? "/" : tmp, parent))
		return refuse(err, path, "parent does not resolve");
	if (!under(parent, g_spool)) return refuse(err, path, "outside the spool");
	snprintf(t->canon, sizeof t->canon, "%s/%s", parent, slash + 1);
	struct stat sp;
	if (stat(parent, &t->pst) != 0) return refuse(err, path, "parent does not resolve");
	if (lstat(t->canon, &t->st) != 0) return refuse(err, path, "cannot lstat");
	if (!S_ISREG(t->st.st_mode)) return refuse(err, path, "not a regular file");
	if (t->st.st_uid != geteuid()) return refuse(err, path, "not owned by the engine uid");
	if (stat(g_spool, &sp) != 0) return refuse(err, path, "spool root not readable");
	dev_t spool_dev = sp.st_dev;
#ifdef DM_TEST
	spool_dev += (dev_t) dm_test_dev_skew;
#endif
	if (t->st.st_dev != spool_dev) return refuse(err, path, "on another device than the spool");
	return DM_OK;
}

typedef struct {
	int found;
	int64_t inode, dev, size;
	int uploaded, reaped;
	char key[256], md5[40];
} regrow;

static int reg_cb(void* u, sqlite3_stmt* st) {
	regrow* r = u;
	r->found = 1;
	r->inode = sqlite3_column_int64(st, 0);
	r->dev = sqlite3_column_int64(st, 1);
	r->size = sqlite3_column_int64(st, 2);
	r->uploaded = sqlite3_column_int(st, 3);
	r->reaped = sqlite3_column_int(st, 4);
	const char* k = (const char*) sqlite3_column_text(st, 5);
	const char* m = (const char*) sqlite3_column_text(st, 6);
	snprintf(r->key, sizeof r->key, "%s", k ? k : "");
	snprintf(r->md5, sizeof r->md5, "%s", m ? m : "");
	return 1;
}

// rule 6
static int registry_check(dm_db* db, const target* t, dm_error* err) {
	regrow r = {0};
	dm_db_each(
		db, "SELECT inode, dev, size, uploaded, reaped, r2_key, md5 FROM spool_files WHERE path=?",
		"s", reg_cb, &r, t->canon
	);
	if (!r.found) return refuse(err, t->canon, "not in the spool registry");
	if (r.reaped) return refuse(err, t->canon, "registry says already reaped");
	if (r.inode != (int64_t) t->st.st_ino)
		return refuse(err, t->canon, "inode differs from registry");
	if (r.dev != (int64_t) t->st.st_dev)
		return refuse(err, t->canon, "device differs from registry");
	if (r.size != (int64_t) t->st.st_size)
		return refuse(err, t->canon, "size differs from registry");
	if (!r.uploaded) return refuse(err, t->canon, "upload not verified");
	if (!r.key[0] || !r.md5[0]) return refuse(err, t->canon, "no verified R2 object recorded");
	return DM_OK;
}

// the parent directory by descriptor: no symlink at its last component, the same directory the
// checks saw, and (where /proc says) still inside the spool. Everything after this acts through
// the descriptor, so a swap of the path afterwards cannot redirect the unlink
static int open_parent(
	const char* canon, const struct stat* pst, char* leaf, size_t leafn, int* out, dm_error* err
) {
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", canon);
	char* slash = strrchr(dir, '/');
	if (!slash || !slash[1] || strlen(slash + 1) >= leafn)
		return refuse(err, canon, "no file name");
	snprintf(leaf, leafn, "%s", slash + 1);
	*slash = 0;
	int fd = open(dir[0] ? dir : "/", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) return refuse(err, canon, "parent directory is not a plain directory");
	struct stat fs;
	if (fstat(fd, &fs) != 0 || fs.st_dev != pst->st_dev || fs.st_ino != pst->st_ino) {
		close(fd);
		return refuse(err, canon, "parent directory changed since the checks");
	}
#ifdef __linux__
	char link[64], real[PATH_MAX];
	snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
	ssize_t k = readlink(link, real, sizeof real - 1);
	if (k > 0) {
		real[k] = 0;
		if (!under(real, g_spool)) {
			close(fd);
			return refuse(err, canon, "parent directory is outside the spool");
		}
	}
#endif
	*out = fd;
	return DM_OK;
}

// the leaf as the descriptor sees it replaces the path-based stat in t->st
static int leaf_stat(
	int dirfd, const char* leaf, struct stat* st, mode_t kind, const char* canon, dm_error* err
) {
	if (fstatat(dirfd, leaf, st, AT_SYMLINK_NOFOLLOW) != 0)
		return refuse(err, canon, "cannot lstat");
	if ((st->st_mode & S_IFMT) != kind)
		return refuse(err, canon, kind == S_IFDIR ? "not a directory" : "not a regular file");
	if (st->st_uid != geteuid()) return refuse(err, canon, "not owned by the engine uid");
	struct stat sp;
	if (stat(g_spool, &sp) != 0) return refuse(err, canon, "spool root not readable");
	dev_t spool_dev = sp.st_dev;
#ifdef DM_TEST
	spool_dev += (dev_t) dm_test_dev_skew;
#endif
	if (st->st_dev != spool_dev) return refuse(err, canon, "on another device than the spool");
	return DM_OK;
}

static int unlink_checks(dm_db* db, const char* path, target* t, dm_error* err) {
	int rc = hard_refusal(path, err);
	if (rc) return rc;
	rc = shape_checks(path, t, err);
	if (rc) return rc;
	return registry_check(db, t, err);
}

static int safe_unlink_mode(dm_db* db, const char* path, const char* mode, dm_error* err) {
	target t;
	int rc = hard_refusal(path, err);
	if (rc) return rc;
	if (strcmp(mode, "off") == 0) return refuse(err, path, "reap_mode is off");
	rc = shape_checks(path, &t, err);
	if (rc) return rc;
	UNLINK_HOOK(1, t.canon);
	char leaf[NAME_MAX + 1];
	int dfd = -1;
	rc = open_parent(t.canon, &t.pst, leaf, sizeof leaf, &dfd, err);
	if (rc) return rc;
	rc = leaf_stat(dfd, leaf, &t.st, S_IFREG, t.canon, err);
	if (!rc) rc = registry_check(db, &t, err);
	if (rc) {
		close(dfd);
		return rc;
	}
	if (strcmp(mode, "on") != 0) {
		close(dfd);
		dm_logf("reap", DM_LOG_INFO, "dry: would unlink %s", t.canon);
		dm_err_set(err, 1, "dry: would unlink %s", t.canon);
		return 1;
	}
	UNLINK_HOOK(2, t.canon);
	if (unlinkat(dfd, leaf, 0) != 0) {
		close(dfd);
		dm_err_set(err, DM_EIO, "unlink %s: %s", t.canon, strerror(errno));
		dm_logf("reap", DM_LOG_ERROR, "unlink failed %s: %s", t.canon, strerror(errno));
		return DM_EIO;
	}
	struct stat after;
	int gone = fstatat(dfd, leaf, &after, AT_SYMLINK_NOFOLLOW) != 0 && errno == ENOENT;
	close(dfd);
	if (!gone) {
		dm_err_set(err, DM_EIO, "still present after unlink: %s", t.canon);
		dm_logf("reap", DM_LOG_ERROR, "still present after unlink %s", t.canon);
		return DM_EIO;
	}
	dm_db_run(db, "UPDATE spool_files SET reaped=1 WHERE path=?", "s", t.canon);
	dm_logf("reap", DM_LOG_INFO, "unlinked %s (%lld bytes)", t.canon, (long long) t.st.st_size);
	return 0;
}

int dm_safe_unlink(dm_db* db, const char* path, dm_error* err) {
	char mode[16];
	dm_set_get(db, "reap_mode", mode, sizeof mode);
	return safe_unlink_mode(db, path, mode, err);
}

// #endregion

// #region registry

int dm_spool_register(
	dm_db* db, const char* path, const char* owner_kind, int64_t owner_id, dm_error* err
) {
	target t;
	int rc = hard_refusal(path, err);
	if (rc) return rc;
	rc = shape_checks(path, &t, err);
	if (rc) return rc;
	if (dm_db_run(
			db,
			"INSERT OR REPLACE INTO spool_files(path, inode, dev, size, uid, created, uploaded,"
			" owner_kind, owner_id) VALUES(?,?,?,?,?,?,0,?,?)",
			"slllllsl", t.canon, (int64_t) t.st.st_ino, (int64_t) t.st.st_dev,
			(int64_t) t.st.st_size, (int64_t) t.st.st_uid, dm_now(), owner_kind, owner_id
		))
		return dm_err_set(err, DM_EIO, "registry write failed: %s", sqlite3_errmsg(db->h));
	return DM_OK;
}

int dm_spool_mark_uploaded(
	dm_db* db, const char* path, const char* r2_key, const char* md5, dm_error* err
) {
	target t;
	int rc = hard_refusal(path, err);
	if (rc) return rc;
	rc = shape_checks(path, &t, err);
	if (rc) return rc;
	dm_db_run(
		db, "UPDATE spool_files SET uploaded=1, r2_key=?, md5=? WHERE path=? AND reaped=0", "sss",
		r2_key, md5, t.canon
	);
	if (dm_db_changes(db) != 1) return dm_err_set(err, DM_EINVAL, "%s is not registered", t.canon);
	return DM_OK;
}

int64_t dm_spool_size(dm_db* db) {
	return dm_db_i64(db, 0, "SELECT COALESCE(SUM(size), 0) FROM spool_files WHERE reaped=0", "");
}

// #endregion

// #region directories

typedef struct {
	char canon[PATH_MAX];
	struct stat st;
	struct stat pst;
} dirtarget;

static int dir_shape(const char* path, dirtarget* t, dm_error* err) {
	if (path[0] != '/') return refuse(err, path, "not absolute");
	if (strstr(path, "..")) return refuse(err, path, "contains ..");
	if (has_glob(path)) return refuse(err, path, "contains glob characters");
	if (!g_spool[0]) return refuse(err, path, "engine root not initialised");
	char tmp[PATH_MAX], parent[PATH_MAX];
	snprintf(tmp, sizeof tmp, "%s", path);
	char* slash = strrchr(tmp, '/');
	if (!slash || !slash[1]) return refuse(err, path, "no directory name");
	*slash = 0;
	if (!realpath(slash == tmp ? "/" : tmp, parent))
		return refuse(err, path, "parent does not resolve");
	if (!under(parent, g_spool)) return refuse(err, path, "outside the spool");
	snprintf(t->canon, sizeof t->canon, "%s/%s", parent, slash + 1);
	// spool/<dir>/<name> is the shallowest directory the engine may remove
	size_t sl = strlen(g_spool);
	const char* rel = t->canon + sl + 1;
	if (strlen(t->canon) <= sl + 1 || !strchr(rel, '/'))
		return refuse(err, path, "too close to the spool root");
	if (stat(parent, &t->pst) != 0) return refuse(err, path, "parent does not resolve");
	if (lstat(t->canon, &t->st) != 0) return refuse(err, path, "cannot lstat");
	if (!S_ISDIR(t->st.st_mode)) return refuse(err, path, "not a directory");
	if (t->st.st_uid != geteuid()) return refuse(err, path, "not owned by the engine uid");
	struct stat sp;
	if (stat(g_spool, &sp) != 0) return refuse(err, path, "spool root not readable");
	dev_t spool_dev = sp.st_dev;
#ifdef DM_TEST
	spool_dev += (dev_t) dm_test_dev_skew;
#endif
	if (t->st.st_dev != spool_dev) return refuse(err, path, "on another device than the spool");
	return DM_OK;
}

int dm_spool_register_dir(
	dm_db* db, const char* path, const char* owner_kind, int64_t owner_id, dm_error* err
) {
	dirtarget t;
	int rc = hard_refusal(path, err);
	if (rc) return rc;
	rc = dir_shape(path, &t, err);
	if (rc) return rc;
	if (dm_db_run(
			db,
			"INSERT OR IGNORE INTO spool_dirs(path, owner_kind, owner_id, created, removed) "
			"VALUES(?,?,?,?,0)",
			"ssll", t.canon, owner_kind, owner_id, dm_now()
		))
		return dm_err_set(err, DM_EIO, "registry write failed: %s", sqlite3_errmsg(db->h));
	return DM_OK;
}

// emptiness through a descriptor on the directory itself, not through its path
static int dir_empty_at(int dirfd, const char* leaf) {
	int fd = openat(dirfd, leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) return 0;
	DIR* d = fdopendir(fd);
	if (!d) {
		close(fd);
		return 0;
	}
	int empty = 1;
	struct dirent* de;
	while ((de = readdir(d)) != NULL)
		if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) {
			empty = 0;
			break;
		}
	closedir(d);
	return empty;
}

static int safe_rmdir_mode(dm_db* db, const char* path, const char* mode, dm_error* err) {
	dirtarget t;
	int rc = hard_refusal(path, err);
	if (rc) return rc;
	if (strcmp(mode, "off") == 0) return refuse(err, path, "reap_mode is off");
	rc = dir_shape(path, &t, err);
	if (rc) return rc;
	if (dm_db_i64(
			db, 0, "SELECT count(*) FROM spool_dirs WHERE path=? AND removed=0", "s", t.canon
		) != 1)
		return refuse(err, t.canon, "not in the directory registry");
	UNLINK_HOOK(1, t.canon);
	char leaf[NAME_MAX + 1];
	int dfd = -1;
	rc = open_parent(t.canon, &t.pst, leaf, sizeof leaf, &dfd, err);
	if (rc) return rc;
	rc = leaf_stat(dfd, leaf, &t.st, S_IFDIR, t.canon, err);
	if (rc) {
		close(dfd);
		return rc;
	}
	if (!dir_empty_at(dfd, leaf)) {
		close(dfd);
		dm_err_set(err, 2, "not empty: %s", t.canon);
		return 2;
	}
	if (strcmp(mode, "on") != 0) {
		close(dfd);
		dm_logf("reap", DM_LOG_INFO, "dry: would rmdir %s", t.canon);
		dm_err_set(err, 1, "dry: would rmdir %s", t.canon);
		return 1;
	}
	UNLINK_HOOK(2, t.canon);
	if (unlinkat(dfd, leaf, AT_REMOVEDIR) != 0) {
		int e = errno;
		close(dfd);
		if (e == ENOTEMPTY || e == EEXIST) {
			dm_err_set(err, 2, "not empty: %s", t.canon);
			return 2;
		}
		dm_err_set(err, DM_EIO, "rmdir %s: %s", t.canon, strerror(e));
		dm_logf("reap", DM_LOG_ERROR, "rmdir failed %s: %s", t.canon, strerror(e));
		return DM_EIO;
	}
	struct stat after;
	int gone = fstatat(dfd, leaf, &after, AT_SYMLINK_NOFOLLOW) != 0 && errno == ENOENT;
	close(dfd);
	if (!gone) {
		dm_err_set(err, DM_EIO, "still present after rmdir: %s", t.canon);
		dm_logf("reap", DM_LOG_ERROR, "still present after rmdir %s", t.canon);
		return DM_EIO;
	}
	dm_db_run(db, "UPDATE spool_dirs SET removed=1 WHERE path=?", "s", t.canon);
	dm_logf("reap", DM_LOG_INFO, "removed empty directory %s", t.canon);
	return 0;
}

int dm_safe_rmdir(dm_db* db, const char* path, dm_error* err) {
	char mode[16];
	dm_set_get(db, "reap_mode", mode, sizeof mode);
	return safe_rmdir_mode(db, path, mode, err);
}

// #endregion

// #region reap pass

typedef struct {
	char path[1024];
	int64_t size;
	char key[256], md5[40];
} cand;

typedef struct {
	cand* v;
	int n, cap;
} candlist;

static int cand_cb(void* u, sqlite3_stmt* st) {
	candlist* l = u;
	if (l->n == l->cap) return 1;
	cand* c = &l->v[l->n++];
	snprintf(c->path, sizeof c->path, "%s", (const char*) sqlite3_column_text(st, 0));
	c->size = sqlite3_column_int64(st, 1);
	snprintf(c->key, sizeof c->key, "%s", (const char*) sqlite3_column_text(st, 2));
	snprintf(c->md5, sizeof c->md5, "%s", (const char*) sqlite3_column_text(st, 3));
	return 0;
}

typedef struct {
	char path[1024];
} dirent_path;

typedef struct {
	dirent_path* v;
	int n, cap;
} dirlist;

static int dir_cb(void* u, sqlite3_stmt* st) {
	dirlist* l = u;
	if (l->n == l->cap) return 1;
	snprintf(
		l->v[l->n++].path, sizeof l->v[0].path, "%s", (const char*) sqlite3_column_text(st, 0)
	);
	return 0;
}

// files per pass; a pass of 5,000 took about 1 s, and 335k reapable files then waited over an hour
#define REAP_FILES 20000
#define REAP_DIRS 5000
static int reap_batch = REAP_FILES, dir_batch = REAP_DIRS;

void dm_reap_internal_batch(int n) {
	reap_batch = n > 0 && n <= REAP_FILES ? n : REAP_FILES;
	dir_batch = n > 0 && n <= REAP_DIRS ? n : REAP_DIRS;
}

int dm_reap_pass(dm_db* db, int dry_run, dm_reap_stats* st, dm_error* err) {
	memset(st, 0, sizeof *st);
	char mode[16];
	dm_set_get(db, "reap_mode", mode, sizeof mode);
	const char* use = dry_run && strcmp(mode, "off") ? "dry" : mode;

	candlist l = {calloc((size_t) reap_batch, sizeof(cand)), 0, reap_batch};
	if (!l.v) return dm_err_set(err, DM_ENOMEM, "out of memory");
	// paths refused before go last, so they cannot fill every batch
	dm_db_each(
		db,
		"SELECT path, size, COALESCE(r2_key,''), COALESCE(md5,'') FROM spool_files"
		" WHERE uploaded=1 AND reaped=0 ORDER BY refused, created, path LIMIT ?",
		"i", cand_cb, &l, reap_batch
	);

	// an asked-for dry run keeps its plan; the daemon's passes overwrite one file, since reap.log
	// already names every unlink and refusal and a pass a minute left 2,285 plans (1.3 GB)
	char ts[20], rel[128];
	dm_utc(ts, dm_now());
	if (dry_run)
		snprintf(rel, sizeof rel, "reports/reap-plan-%s.tsv", ts);
	else
		snprintf(rel, sizeof rel, "reports/reap-plan-latest.tsv");
	if (dm_path(st->plan, sizeof st->plan, rel)) {
		free(l.v);
		return dm_err_set(err, DM_EINVAL, "plan path too long");
	}
	FILE* f = fopen(st->plan, "w");
	if (!f) {
		free(l.v);
		return dm_err_set(err, DM_EIO, "cannot write %s: %s", st->plan, strerror(errno));
	}
	fprintf(f, "# mode=%s dry_run=%d\npath\tsize\tr2_key\tmd5\tdecision\n", mode, dry_run);
	for (int i = 0; i < l.n; i++) {
		target t;
		dm_error e;
		int rc = unlink_checks(db, l.v[i].path, &t, &e);
		fprintf(
			f, "%s\t%lld\t%s\t%s\t%s\n", l.v[i].path, (long long) l.v[i].size, l.v[i].key,
			l.v[i].md5, rc ? e.msg : "unlink"
		);
	}
	// the same directories came up every pass; one count instead of a line each (reap.log names
	// every directory actually removed)
	fprintf(
		f, "# directories tried when empty: %lld\n",
		(long long) dm_db_i64(
			db, 0, "SELECT min(count(*), ?) FROM spool_dirs WHERE removed=0", "i", dir_batch
		)
	);
	fflush(f);
	fsync(fileno(f));
	fclose(f);
	st->considered = l.n;

	for (int i = 0; i < l.n; i++) {
		dm_error e;
		int rc = safe_unlink_mode(db, l.v[i].path, use, &e);
		if (rc == 0)
			st->unlinked++, st->bytes += l.v[i].size;
		else if (rc == 1)
			st->would++;
		else {
			st->refused++;
			dm_db_run(
				db, "UPDATE spool_files SET refused=refused+1 WHERE path=?", "s", l.v[i].path
			);
		}
	}
	free(l.v);

	// registered extraction directories, deepest first so a parent is empty by the time it is tried
	dirlist dl = {calloc((size_t) dir_batch, sizeof(dirent_path)), 0, dir_batch};
	if (dl.v) {
		dm_db_each(
			db,
			"SELECT path FROM spool_dirs WHERE removed=0 ORDER BY refused, length(path) DESC, path"
			" LIMIT ?",
			"i", dir_cb, &dl, dir_batch
		);
		for (int i = 0; i < dl.n; i++) {
			dm_error e;
			int rc = safe_rmdir_mode(db, dl.v[i].path, use, &e);
			if (rc == 0)
				st->dirs_removed++;
			else if (rc == 1)
				st->dirs_would++;
			else {
				if (rc == 2) st->dirs_kept++;
				dm_db_run(
					db, "UPDATE spool_dirs SET refused=refused+1 WHERE path=?", "s", dl.v[i].path
				);
			}
		}
		free(dl.v);
	}
	dm_logf(
		"reap", DM_LOG_INFO,
		"pass mode=%s considered=%d unlinked=%d would=%d refused=%d dirs removed=%d would=%d "
		"kept=%d plan=%s",
		use, st->considered, st->unlinked, st->would, st->refused, st->dirs_removed, st->dirs_would,
		st->dirs_kept, st->plan
	);
	return DM_OK;
}

// #endregion
