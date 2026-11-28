#ifndef DM_LOG_H
#define DM_LOG_H

#include "engine.h"

enum
{
	DM_LOG_DEBUG,
	DM_LOG_INFO,
	DM_LOG_WARN,
	DM_LOG_ERROR
};

// dir is ROOT/logs; without it everything goes to stderr
void dm_log_init(const char* dir);
void dm_log_set_limit(int64_t bytes); // rotate a log once it passes this size (default 32 MiB)
void dm_log_set_level(int level);
void dm_log_set_stderr(int on);

void dm_logf(const char* name, int level, const char* fmt, ...)
	__attribute__((format(printf, 3, 4)));
#define dm_log(level, ...) dm_logf("engine", (level), __VA_ARGS__)

// last n lines of logs/<name>.log
int dm_log_tail(const char* name, int n, dm_buf* out);

#endif
