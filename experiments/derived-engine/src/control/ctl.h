#ifndef DM_CTL_H
#define DM_CTL_H

#include "db.h"
#include "io.h"
#include <stdio.h>

// the interim interpretation of the M outcomes from what the db holds; marked interim.
// frozen includes the test split, otherwise it is left out
int dm_report_build(dm_db* db, int full, int frozen, dm_buf* out);

// adds or updates a source row (matched by id); counts go to the three out parameters
int dm_ctl_add_source(
	dm_db* db, const dm_source* src, int64_t max_bytes, const char* sha, int64_t run,
	const char* grp, int* added, int* changed, int* same
);

// the control CLI: argv[0] is the command; returns the process exit code
int dm_ctl_main(int argc, char** argv);

// 1 when the daemon holds state/daemon.pid under its lock; *pid gets the pid it wrote
int dm_daemon_alive(int* pid);

// runs the queued import-snapshots requests (control keys import:req:<label>); returns how many ran
int dm_import_pending(dm_db* db);
// runs the queued retag-snapshots requests (control keys retag:req:<label>); returns how many ran
int dm_retag_pending(dm_db* db);

#endif
