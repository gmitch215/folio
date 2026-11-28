#ifndef DM_UTIL_H
#define DM_UTIL_H

#include "engine.h"
#include <signal.h>
#include <stdarg.h>

// #region errors and hashing

int dm_err_set(dm_error* e, int code, const char* fmt, ...) __attribute__((format(printf, 3, 4)));

void dm_sha256(const void* p, size_t n, uint8_t out[32]);
void dm_sha256_hex(const void* p, size_t n, char out[65]);
int dm_sha256_file(const char* path, char out[65], int64_t* size, dm_error* err);
void dm_md5_hex(const void* p, size_t n, char out[33]);
int dm_md5_file(const char* path, char out[33], dm_error* err);
void dm_hex(const uint8_t* p, size_t n, char* out);  // 2n chars plus NUL
int dm_unhex(const char* s, uint8_t* out, size_t n); // 0 ok, -1 bad

// #endregion

// #region time, sizes, files

double dm_mono(void);                 // seconds, CLOCK_MONOTONIC
int64_t dm_now(void);                 // unix seconds
void dm_utc(char out[20], int64_t t); // 20261124T123456Z
int64_t dm_parse_size(const char* s); // 4M, 60G, 512, 1.5G; 1024-based; -1 invalid
void dm_fmt_size(char* out, size_t n, uint64_t v);
int dm_mkdir_p(const char* path, dm_error* err);
int dm_read_file(const char* path, dm_buf* out, size_t max, dm_error* err);
int dm_write_file(const char* path, const void* p, size_t n, dm_error* err); // tmp + rename
// box-wide download lock dir: DERIVED_NET_LOCK when set, else /tmp/derived-net.lock
const char* dm_net_lock_path(void);

// #endregion

// #region subprocesses

typedef struct dm_run_opts {
	char* const* argv;      // argv[0] is looked up on PATH; never a shell
	const char* stdin_path; // NULL: /dev/null
	const void* stdin_data; // written to a pipe when set (wins over stdin_path)
	size_t stdin_len;
	const char* stdout_path; // file, truncated; NULL: captured into out when out is set
	const char* stderr_path; // file; NULL: merged into stdout, or /dev/null without capture
	dm_buf* out;             // capture buffer (stdout, plus stderr unless stderr_path)
	size_t out_cap;          // max captured bytes, 0 = 16 MiB
	int timeout_ms;          // 0 = none; SIGTERM, then SIGKILL after kill_grace_ms
	int kill_grace_ms;       // 0 = 5000
} dm_run_opts;

// DM_OK with *status set (128+sig when signalled); DM_ESUB on spawn failure or timeout;
// DM_ELIMIT when the capture cap was hit (the child is killed)
int dm_run_argv(const dm_run_opts* o, int* status, dm_error* err);
void dm_run_killall(int sig);
// set by the daemon on SIGTERM or a stop request; long jobs check it between network calls
extern volatile sig_atomic_t dm_stop_flag;

// #endregion

#endif
