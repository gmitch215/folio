#ifndef DM_SAFEIO_H
#define DM_SAFEIO_H

#include "db.h"

// #region root

// creates the standard directories below ROOT
int dm_root_init(const char* root, dm_error* err);
const char* dm_root(void);
const char* dm_spool_root(void);
// ROOT/rel into out; DM_EINVAL when it would not fit
int dm_path(char* out, size_t n, const char* rel);
// 1 when realpath(path) is root or below it; no `..`, no symlink escapes; the leaf may be new
int dm_path_inside(const char* root, const char* path);

#ifdef DM_TEST
extern int dm_test_dev_skew; // added to the spool root's st_dev to fake another device
// called by safe_unlink and safe_rmdir with stage 1 (checks done, parent not yet opened) and stage
// 2 (parent open, about to unlink) so a test can swap the path in between
extern void (*dm_test_unlink_hook)(int stage, const char* canon);
#endif

// #endregion

// #region spool registry and deletion

// registers an existing regular file inside ROOT/spool (path, inode, dev, size, uid, created)
int dm_spool_register(
	dm_db* db, const char* path, const char* owner_kind, int64_t owner_id, dm_error* err
);
// r2_key names the verified object that holds this file's content (its own, or the pack)
int dm_spool_mark_uploaded(
	dm_db* db, const char* path, const char* r2_key, const char* md5, dm_error* err
);
int64_t dm_spool_size(dm_db* db);

// the one deletion path: 0 unlinked, 1 dry (would unlink), DM_EREFUSE with the reason in err
int dm_safe_unlink(dm_db* db, const char* path, dm_error* err);

// registers an existing directory inside ROOT/spool that the engine made (an extraction tree)
int dm_spool_register_dir(
	dm_db* db, const char* path, const char* owner_kind, int64_t owner_id, dm_error* err
);
// rmdir of one registered, empty directory, deeper than ROOT/spool/<dir>/: 0 removed, 1 dry,
// 2 not empty, DM_EREFUSE with the reason in err
int dm_safe_rmdir(dm_db* db, const char* path, dm_error* err);

typedef struct dm_reap_stats {
	int dirs_removed, dirs_would, dirs_kept;
	int considered, unlinked, would, refused;
	int64_t bytes;
	char plan[512];
} dm_reap_stats;

// writes reports/reap-plan-<utc>.tsv first; acts only when reap_mode is on and dry_run is 0
// test seam: candidates per reap pass (default 5,000)
void dm_reap_internal_batch(int n);
int dm_reap_pass(dm_db* db, int dry_run, dm_reap_stats* st, dm_error* err);

// #endregion

#endif
