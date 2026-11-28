#ifndef DM_SHARD_H
#define DM_SHARD_H

#include "db.h"

// every kind below has a file in spool/out, a shards row, and an R2 key chosen when it opens:
// ndjson/tsv shards are concatenated zstd frames (valid at any flush), packs come from pack.c

#define DM_ROWS_HEADER                                                                             \
	"bin_id\tsnap_id\tpage\tfamily\tc_zero\tc_const\tc_module\tc_temporal\tc_tdelta\tc_match"      \
	"\tc_lut\tc_stride1\tc_stridec\tc_up\tc_med\tc_w32\tc_w64\tc_zstd1\tc_raw\tlive\tchanged"      \
	"\th0_milli\tbest\tflags\tsplit\tf0\tf1\tf2\tf3\tf4\tf5\tf6\tf7\tf8\tf9\tf10\tf11\n"

typedef struct dm_ack {
	const char* table; // a job table whose row is completed when the data is durable
	int64_t id;
	char owner[40];
} dm_ack;

// memory only; blocks while more than 64 MiB is buffered. ack may be NULL
int dm_shard_put(const char* kind, const void* p, size_t n, int64_t rows, const dm_ack* ack);
// tick thread only: compress and append buffers, complete acked jobs, seal by size or age;
// force seals everything that is open
int dm_shard_flush(dm_db* db, const dm_cfg* cfg, int run, int force);
// startup: open ndjson shards are sealed as they are; open packs are abandoned and their
// binaries and snapshots go back to the store and snappack stages
int dm_shard_recover(dm_db* db);
size_t dm_shard_buffered(void);

// kind is "bin" (shared by every run) or "snap"; returns the shards row id in *shard_id
int dm_pack_put(
	dm_db* db, const dm_cfg* cfg, int run, const char* kind, const char* name, const uint8_t* buf,
	size_t len, const char* extra, int64_t* shard_id, uint64_t* off, uint64_t* clen, dm_error* err
);
int dm_pack_tick(dm_db* db, const dm_cfg* cfg, int force);

// a sealed file that is not a shard of ours (corpus yaml, report, manifest, README): creates the
// shards row in status sealed with the given R2 key, after registering the file in the spool
int dm_shard_add_file(
	dm_db* db, const char* kind, int run, const char* path, const char* r2_key, dm_error* err
);

#endif
