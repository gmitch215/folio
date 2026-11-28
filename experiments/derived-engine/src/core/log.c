#include "log.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static char dir[512];
static int64_t limit = 32 << 20;
static int min_level = DM_LOG_INFO;
static int to_stderr;

static const char* const secret_env[] = {
	"CLOUDFLARE_R2_SECRET_ACCESS_KEY",
	"CLOUDFLARE_R2_KEY_ID",
	"CLOUDFLARE_ACCOUNT_ID",
	"CLOUDFLARE_API_TOKEN",
	"FREE_CLOUDFLARE_API_TOKEN",
	"FREE_CLOUDFLARE_ACCOUNT_ID",
	NULL
};

void dm_log_init(const char* d) {
	pthread_mutex_lock(&mu);
	snprintf(dir, sizeof dir, "%s", d ? d : "");
	pthread_mutex_unlock(&mu);
}

void dm_log_set_limit(int64_t bytes) {
	limit = bytes;
}

void dm_log_set_level(int level) {
	min_level = level;
}

void dm_log_set_stderr(int on) {
	to_stderr = on;
}

// replace the value of any credential variable that shows up in a message
static void redact(char* msg) {
	for (int i = 0; secret_env[i]; i++) {
		const char* v = getenv(secret_env[i]);
		size_t vl = v ? strlen(v) : 0;
		if (vl < 8) continue;
		char* at;
		while ((at = strstr(msg, v)) != NULL) {
			memmove(at + 3, at + vl, strlen(at + vl) + 1);
			memcpy(at, "***", 3);
		}
	}
}

// the oldest file is emptied with ftruncate, then the rest shift up by rename
static void rotate(const char* base) {
	char a[600], b[600];
	snprintf(a, sizeof a, "%s.3", base);
	int fd = open(a, O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		if (ftruncate(fd, 0) != 0) {
		}
		close(fd);
	}
	for (int i = 2; i >= 1; i--) {
		snprintf(a, sizeof a, "%s.%d", base, i);
		snprintf(b, sizeof b, "%s.%d", base, i + 1);
		if (rename(a, b) != 0 && errno != ENOENT) {
		}
	}
	snprintf(b, sizeof b, "%s.1", base);
	if (rename(base, b) != 0 && errno != ENOENT) {
	}
}

void dm_logf(const char* name, int level, const char* fmt, ...) {
	if (level < min_level) return;
	char msg[2048];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof msg, fmt, ap);
	va_end(ap);
	redact(msg);
	for (char* c = msg; *c; c++)
		if (*c == '\n' || *c == '\r') *c = ' ';
	static const char* const lv[] = {"DEBUG", "INFO", "WARN", "ERROR"};
	char ts[20], line[2200];
	dm_utc(ts, dm_now());
	int n = snprintf(line, sizeof line, "%s %-5s %s\n", ts, lv[level & 3], msg);
	if (n >= (int) sizeof line) n = (int) sizeof line - 1;

	pthread_mutex_lock(&mu);
	if (!dir[0] || to_stderr) {
		if (write(2, line, (size_t) n) < 0) {
		}
	}
	if (dir[0]) {
		char path[600];
		snprintf(path, sizeof path, "%s/%s.log", dir, name);
		struct stat st;
		if (stat(path, &st) == 0 && st.st_size >= limit) rotate(path);
		int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0664);
		if (fd >= 0) {
			if (write(fd, line, (size_t) n) < 0) {
			}
			close(fd);
		}
	}
	pthread_mutex_unlock(&mu);
}

int dm_log_tail(const char* name, int n, dm_buf* out) {
	char path[600];
	pthread_mutex_lock(&mu);
	snprintf(path, sizeof path, "%s/%s.log", dir, name);
	pthread_mutex_unlock(&mu);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return DM_EIO;
	struct stat st;
	fstat(fd, &st);
	off_t span = st.st_size < (1 << 20) ? st.st_size : (1 << 20);
	char* b = malloc((size_t) span + 1);
	if (!b) {
		close(fd);
		return DM_ENOMEM;
	}
	ssize_t r = pread(fd, b, (size_t) span, st.st_size - span);
	close(fd);
	if (r < 0) r = 0;
	b[r] = 0;
	char* p = b + r;
	int lines = 0;
	while (p > b) {
		p--;
		if (*p == '\n' && p != b + r - 1 && ++lines == n) {
			p++;
			break;
		}
	}
	dm_buf_put(out, p, (size_t) (b + r - p));
	free(b);
	return DM_OK;
}
