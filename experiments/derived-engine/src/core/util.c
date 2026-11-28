#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char** environ;

// #region errors

int dm_err_set(dm_error* e, int code, const char* fmt, ...) {
	if (e) {
		e->code = code;
		va_list ap;
		va_start(ap, fmt);
		vsnprintf(e->msg, sizeof e->msg, fmt, ap);
		va_end(ap);
	}
	return code;
}

// #endregion

// #region buffer

static int buf_reserve(dm_buf* b, size_t extra) {
	size_t need = b->n + extra + 1;
	if (need < b->n) return DM_ENOMEM;
	if (need <= b->cap) return DM_OK;
	size_t cap = b->cap ? b->cap : 256;
	while (cap < need) {
		if (cap > SIZE_MAX / 2) return DM_ENOMEM;
		cap *= 2;
	}
	uint8_t* p = realloc(b->p, cap);
	if (!p) return DM_ENOMEM;
	b->p = p;
	b->cap = cap;
	return DM_OK;
}

// the buffer always keeps a NUL after the last byte so it can be read as a string
int dm_buf_put(dm_buf* b, const void* p, size_t n) {
	int rc = buf_reserve(b, n);
	if (rc) return rc;
	if (n) memcpy(b->p + b->n, p, n);
	b->n += n;
	b->p[b->n] = 0;
	return DM_OK;
}

int dm_buf_printf(dm_buf* b, const char* fmt, ...) {
	va_list ap, ap2;
	va_start(ap, fmt);
	va_copy(ap2, ap);
	int n = vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	if (n < 0) {
		va_end(ap2);
		return DM_EINVAL;
	}
	int rc = buf_reserve(b, (size_t) n);
	if (rc == DM_OK) {
		vsnprintf((char*) b->p + b->n, (size_t) n + 1, fmt, ap2);
		b->n += (size_t) n;
	}
	va_end(ap2);
	return rc;
}

void dm_buf_free(dm_buf* b) {
	free(b->p);
	b->p = NULL;
	b->n = b->cap = 0;
}

// #endregion

// #region memory

#define SLAB_PAGES 256u

typedef struct slab {
	struct slab* next;
	uint8_t* base;
	uint32_t used;
} slab;

int dm_mem_init(dm_mem* m, uint64_t size) {
	memset(m, 0, sizeof *m);
	if (size / DM_PAGE > UINT32_MAX) return DM_ELIMIT;
	m->size = size;
	m->npages = (uint32_t) ((size + DM_PAGE - 1) / DM_PAGE);
	if (m->npages) {
		m->pages = calloc(m->npages, sizeof *m->pages);
		if (!m->pages) return DM_ENOMEM;
	}
	return DM_OK;
}

uint8_t* dm_mem_page_rw(dm_mem* m, uint32_t page) {
	if (page >= m->npages) return NULL;
	if (m->pages[page]) return m->pages[page];
	slab* s = m->pool;
	if (!s || s->used == SLAB_PAGES) {
		slab* n = malloc(sizeof *n);
		if (!n) return NULL;
		n->base = calloc(SLAB_PAGES, DM_PAGE);
		if (!n->base) {
			free(n);
			return NULL;
		}
		n->used = 0;
		n->next = s;
		m->pool = s = n;
	}
	uint8_t* p = s->base + (size_t) s->used++ * DM_PAGE;
	m->pages[page] = p;
	return p;
}

const uint8_t* dm_mem_page(const dm_mem* m, uint32_t page) {
	return page < m->npages ? m->pages[page] : NULL;
}

void dm_mem_free(dm_mem* m) {
	slab* s = m->pool;
	while (s) {
		slab* n = s->next;
		free(s->base);
		free(s);
		s = n;
	}
	free(m->pages);
	memset(m, 0, sizeof *m);
}

// #endregion

// #region hashing

static void digest(const EVP_MD* md, const void* p, size_t n, uint8_t* out) {
	EVP_MD_CTX* c = EVP_MD_CTX_new();
	unsigned int len = 0;
	EVP_DigestInit_ex(c, md, NULL);
	EVP_DigestUpdate(c, p, n);
	EVP_DigestFinal_ex(c, out, &len);
	EVP_MD_CTX_free(c);
}

void dm_hex(const uint8_t* p, size_t n, char* out) {
	static const char d[] = "0123456789abcdef";
	for (size_t i = 0; i < n; i++) {
		out[2 * i] = d[p[i] >> 4];
		out[2 * i + 1] = d[p[i] & 15];
	}
	out[2 * n] = 0;
}

int dm_unhex(const char* s, uint8_t* out, size_t n) {
	for (size_t i = 0; i < n; i++) {
		int v = 0;
		for (int k = 0; k < 2; k++) {
			char c = s[2 * i + k];
			int d = c >= '0' && c <= '9'   ? c - '0'
					: c >= 'a' && c <= 'f' ? c - 'a' + 10
					: c >= 'A' && c <= 'F' ? c - 'A' + 10
										   : -1;
			if (d < 0) return -1;
			v = v * 16 + d;
		}
		out[i] = (uint8_t) v;
	}
	return 0;
}

void dm_sha256(const void* p, size_t n, uint8_t out[32]) {
	digest(EVP_sha256(), p, n, out);
}

void dm_sha256_hex(const void* p, size_t n, char out[65]) {
	uint8_t d[32];
	dm_sha256(p, n, d);
	dm_hex(d, 32, out);
}

void dm_md5_hex(const void* p, size_t n, char out[33]) {
	uint8_t d[16];
	digest(EVP_md5(), p, n, d);
	dm_hex(d, 16, out);
}

static int hash_file(
	const EVP_MD* md, size_t dlen, const char* path, char* out, int64_t* size, dm_error* err
) {
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return dm_err_set(err, DM_EIO, "open %s: %s", path, strerror(errno));
	EVP_MD_CTX* c = EVP_MD_CTX_new();
	EVP_DigestInit_ex(c, md, NULL);
	static _Thread_local uint8_t chunk[1 << 16];
	int64_t total = 0;
	for (;;) {
		ssize_t r = read(fd, chunk, sizeof chunk);
		if (r < 0 && errno == EINTR) continue;
		if (r < 0) {
			int e = errno;
			close(fd);
			EVP_MD_CTX_free(c);
			return dm_err_set(err, DM_EIO, "read %s: %s", path, strerror(e));
		}
		if (r == 0) break;
		EVP_DigestUpdate(c, chunk, (size_t) r);
		total += r;
	}
	close(fd);
	uint8_t d[32];
	unsigned int len = 0;
	EVP_DigestFinal_ex(c, d, &len);
	EVP_MD_CTX_free(c);
	dm_hex(d, dlen, out);
	if (size) *size = total;
	return DM_OK;
}

int dm_sha256_file(const char* path, char out[65], int64_t* size, dm_error* err) {
	return hash_file(EVP_sha256(), 32, path, out, size, err);
}

int dm_md5_file(const char* path, char out[33], dm_error* err) {
	return hash_file(EVP_md5(), 16, path, out, NULL, err);
}

// #endregion

// #region time and sizes

double dm_mono(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double) t.tv_sec + (double) t.tv_nsec / 1e9;
}

int64_t dm_now(void) {
	return (int64_t) time(NULL);
}

void dm_utc(char out[20], int64_t t) {
	time_t tt = (time_t) t;
	struct tm tm;
	gmtime_r(&tt, &tm);
	strftime(out, 20, "%Y%m%dT%H%M%SZ", &tm);
}

int64_t dm_parse_size(const char* s) {
	if (!s || !*s) return -1;
	char* end;
	errno = 0;
	double v = strtod(s, &end);
	if (end == s || errno || v < 0 || v != v) return -1;
	double mul = 1;
	switch (toupper((unsigned char) *end)) {
		case 0: break;
		case 'K':
			mul = 1024.0;
			end++;
			break;
		case 'M':
			mul = 1048576.0;
			end++;
			break;
		case 'G':
			mul = 1073741824.0;
			end++;
			break;
		case 'T':
			mul = 1099511627776.0;
			end++;
			break;
		case 'B': break;
		default: return -1;
	}
	if (toupper((unsigned char) *end) == 'I') end++;
	if (toupper((unsigned char) *end) == 'B') end++;
	if (*end) return -1;
	v *= mul;
	if (v > 9.0e18) return -1;
	return (int64_t) v;
}

void dm_fmt_size(char* out, size_t n, uint64_t v) {
	static const char* u[] = {"B", "KiB", "MiB", "GiB", "TiB"};
	double d = (double) v;
	int i = 0;
	while (d >= 1024 && i < 4) {
		d /= 1024;
		i++;
	}
	if (i == 0)
		snprintf(out, n, "%llu B", (unsigned long long) v);
	else
		snprintf(out, n, "%.1f %s", d, u[i]);
}

// #endregion

// #region files

int dm_mkdir_p(const char* path, dm_error* err) {
	char tmp[1024];
	size_t len = strlen(path);
	if (len == 0 || len >= sizeof tmp) return dm_err_set(err, DM_EINVAL, "bad path length");
	memcpy(tmp, path, len + 1);
	for (size_t i = 1; i <= len; i++) {
		if (tmp[i] != '/' && tmp[i] != 0) continue;
		char c = tmp[i];
		tmp[i] = 0;
		if (mkdir(tmp, 0775) != 0 && errno != EEXIST)
			return dm_err_set(err, DM_EIO, "mkdir %s: %s", tmp, strerror(errno));
		tmp[i] = c;
	}
	return DM_OK;
}

int dm_read_file(const char* path, dm_buf* out, size_t max, dm_error* err) {
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return dm_err_set(err, DM_EIO, "open %s: %s", path, strerror(errno));
	uint8_t chunk[1 << 16];
	for (;;) {
		ssize_t r = read(fd, chunk, sizeof chunk);
		if (r < 0 && errno == EINTR) continue;
		if (r < 0) {
			close(fd);
			return dm_err_set(err, DM_EIO, "read %s: %s", path, strerror(errno));
		}
		if (r == 0) break;
		if (max && out->n + (size_t) r > max) {
			close(fd);
			return dm_err_set(err, DM_ELIMIT, "%s is larger than %zu bytes", path, max);
		}
		if (dm_buf_put(out, chunk, (size_t) r)) {
			close(fd);
			return dm_err_set(err, DM_ENOMEM, "out of memory reading %s", path);
		}
	}
	close(fd);
	return DM_OK;
}

// umask(2) cannot be read without setting it, which races between threads; /proc can
static mode_t process_umask(void) {
	mode_t m = 022;
	FILE* f = fopen("/proc/self/status", "r");
	if (!f) return m;
	char line[128];
	unsigned v;
	while (fgets(line, sizeof line, f))
		if (sscanf(line, "Umask: %o", &v) == 1) {
			m = (mode_t) v;
			break;
		}
	fclose(f);
	return m;
}

int dm_write_file(const char* path, const void* p, size_t n, dm_error* err) {
	// a unique temp per call: worker threads share one pid, and a pid-named temp let two writers of
	// the same path truncate each other's file and rename a partial one into place
	char tmp[1100];
	snprintf(tmp, sizeof tmp, "%s.tmp.XXXXXX", path);
	int fd = mkostemp(tmp, O_CLOEXEC);
	if (fd < 0) return dm_err_set(err, DM_EIO, "create temp for %s: %s", path, strerror(errno));
	if (fchmod(fd, 0664 & ~process_umask()) != 0) {
		int e = errno;
		close(fd);
		return dm_err_set(err, DM_EIO, "chmod %s: %s", tmp, strerror(e));
	}
	const uint8_t* q = p;
	while (n) {
		ssize_t w = write(fd, q, n);
		if (w < 0 && errno == EINTR) continue;
		if (w < 0) {
			int e = errno;
			close(fd);
			return dm_err_set(err, DM_EIO, "write %s: %s", tmp, strerror(e));
		}
		q += w;
		n -= (size_t) w;
	}
	fsync(fd);
	close(fd);
	if (rename(tmp, path) != 0)
		return dm_err_set(err, DM_EIO, "rename %s: %s", path, strerror(errno));
	return DM_OK;
}

const char* dm_net_lock_path(void) {
	const char* p = getenv("DERIVED_NET_LOCK");
	return p && *p ? p : "/tmp/derived-net.lock";
}

// #endregion

// #region subprocesses

#define MAX_CHILDREN 64

static pthread_mutex_t kids_mu = PTHREAD_MUTEX_INITIALIZER;
static pid_t kids[MAX_CHILDREN];

static void kid_add(pid_t p) {
	pthread_mutex_lock(&kids_mu);
	for (int i = 0; i < MAX_CHILDREN; i++)
		if (!kids[i]) {
			kids[i] = p;
			break;
		}
	pthread_mutex_unlock(&kids_mu);
}

static void kid_del(pid_t p) {
	pthread_mutex_lock(&kids_mu);
	for (int i = 0; i < MAX_CHILDREN; i++)
		if (kids[i] == p) kids[i] = 0;
	pthread_mutex_unlock(&kids_mu);
}

volatile sig_atomic_t dm_stop_flag;

void dm_run_killall(int sig) {
	pthread_mutex_lock(&kids_mu);
	for (int i = 0; i < MAX_CHILDREN; i++)
		if (kids[i] > 0) kill(-kids[i], sig);
	pthread_mutex_unlock(&kids_mu);
}

static int status_code(int st) {
	if (WIFEXITED(st)) return WEXITSTATUS(st);
	if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
	return -1;
}

static void set_nonblock(int fd) {
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

int dm_run_argv(const dm_run_opts* o, int* status, dm_error* err) {
	int inp[2] = {-1, -1}, outp[2] = {-1, -1};
	int rc = DM_OK, st = 0;
	size_t cap = o->out_cap ? o->out_cap : (16u << 20);
	size_t start = o->out ? o->out->n : 0;
	int capture = o->out && !o->stdout_path;
	int grace = o->kill_grace_ms ? o->kill_grace_ms : 5000;
	if (status) *status = -1;
	if (!o->argv || !o->argv[0]) return dm_err_set(err, DM_EINVAL, "empty argv");
	if (o->stdin_data && pipe2(inp, O_CLOEXEC) != 0)
		return dm_err_set(err, DM_ESUB, "pipe: %s", strerror(errno));
	if (capture && pipe2(outp, O_CLOEXEC) != 0) {
		if (inp[0] >= 0) close(inp[0]), close(inp[1]);
		return dm_err_set(err, DM_ESUB, "pipe: %s", strerror(errno));
	}

	posix_spawn_file_actions_t fa;
	posix_spawnattr_t at;
	posix_spawn_file_actions_init(&fa);
	posix_spawnattr_init(&at);
	sigset_t none, all;
	sigemptyset(&none);
	sigfillset(&all);
	posix_spawnattr_setsigmask(&at, &none);
	posix_spawnattr_setsigdefault(&at, &all);
	posix_spawnattr_setpgroup(&at, 0);
	posix_spawnattr_setflags(
		&at, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP
	);

	if (o->stdin_data)
		posix_spawn_file_actions_adddup2(&fa, inp[0], 0);
	else
		posix_spawn_file_actions_addopen(
			&fa, 0, o->stdin_path ? o->stdin_path : "/dev/null", O_RDONLY, 0
		);
	if (capture)
		posix_spawn_file_actions_adddup2(&fa, outp[1], 1);
	else
		posix_spawn_file_actions_addopen(
			&fa, 1, o->stdout_path ? o->stdout_path : "/dev/null", O_WRONLY | O_CREAT | O_TRUNC,
			0644
		);
	if (o->stderr_path)
		posix_spawn_file_actions_addopen(
			&fa, 2, o->stderr_path, O_WRONLY | O_CREAT | O_TRUNC, 0644
		);
	else if (capture)
		posix_spawn_file_actions_adddup2(&fa, outp[1], 2);
	else
		posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);

	pid_t pid;
	int sp = posix_spawnp(&pid, o->argv[0], &fa, &at, o->argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	posix_spawnattr_destroy(&at);
	if (inp[0] >= 0) close(inp[0]);
	if (outp[1] >= 0) close(outp[1]);
	if (sp != 0) {
		if (inp[1] >= 0) close(inp[1]);
		if (outp[0] >= 0) close(outp[0]);
		return dm_err_set(err, DM_ESUB, "spawn %s: %s", o->argv[0], strerror(sp));
	}
	kid_add(pid);

	int rfd = outp[0], wfd = inp[1];
	size_t woff = 0;
	if (rfd >= 0) set_nonblock(rfd);
	if (wfd >= 0) {
		set_nonblock(wfd);
		signal(SIGPIPE, SIG_IGN);
	}
	double t0 = dm_mono(), term_at = 0;
	int exited = 0, termed = 0, timed_out = 0, limited = 0;
	char chunk[1 << 15];
	while (!exited) {
		struct pollfd p[2];
		int np = 0;
		if (rfd >= 0) p[np++] = (struct pollfd){rfd, POLLIN, 0};
		if (wfd >= 0) p[np++] = (struct pollfd){wfd, POLLOUT, 0};
		if (np)
			poll(p, (nfds_t) np, 50);
		else {
			struct timespec ts = {0, 20 * 1000 * 1000};
			nanosleep(&ts, NULL);
		}
		if (rfd >= 0) {
			for (;;) {
				ssize_t r = read(rfd, chunk, sizeof chunk);
				if (r > 0) {
					if (o->out->n - start + (size_t) r > cap) {
						limited = 1;
						kill(-pid, SIGKILL);
						r = (ssize_t) (cap - (o->out->n - start));
					}
					if (r > 0 && dm_buf_put(o->out, chunk, (size_t) r)) rc = DM_ENOMEM;
					if (limited) break;
					continue;
				}
				if (r == 0) {
					close(rfd);
					rfd = -1;
				}
				break;
			}
		}
		if (wfd >= 0) {
			while (woff < o->stdin_len) {
				ssize_t w = write(wfd, (const char*) o->stdin_data + woff, o->stdin_len - woff);
				if (w > 0) {
					woff += (size_t) w;
					continue;
				}
				break;
			}
			if (woff >= o->stdin_len) {
				close(wfd);
				wfd = -1;
			}
		}
		pid_t w = waitpid(pid, &st, WNOHANG);
		if (w == pid) {
			exited = 1;
			break;
		}
		double now = dm_mono();
		if (o->timeout_ms > 0 && !termed && now - t0 > o->timeout_ms / 1000.0) {
			termed = timed_out = 1;
			term_at = now;
			kill(-pid, SIGTERM);
		}
		else if (termed && now - term_at > grace / 1000.0) {
			kill(-pid, SIGKILL);
			term_at = now;
		}
	}
	if (rfd >= 0) {
		ssize_t r;
		while ((r = read(rfd, chunk, sizeof chunk)) > 0 && !limited) {
			if (o->out->n - start + (size_t) r > cap) {
				limited = 1;
				r = (ssize_t) (cap - (o->out->n - start));
			}
			if (r > 0) dm_buf_put(o->out, chunk, (size_t) r);
		}
		close(rfd);
	}
	if (wfd >= 0) close(wfd);
	kid_del(pid);
	if (status) *status = status_code(st);
	if (rc) return dm_err_set(err, rc, "out of memory capturing output");
	if (timed_out) return dm_err_set(err, DM_ESUB, "timeout after %d ms", o->timeout_ms);
	if (limited) return dm_err_set(err, DM_ELIMIT, "output cap of %zu bytes reached", cap);
	return DM_OK;
}

// #endregion
