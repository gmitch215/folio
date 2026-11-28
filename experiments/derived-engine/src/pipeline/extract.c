#include "io.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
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

#define MAX_DEPTH 3
#define MAX_MEMBERS 200000u
#define ORIGIN_MAX 1024

typedef struct ex {
	const char* tmp;
	int64_t max_bytes;
	uint64_t seq;
	dm_wasm_emit emit;
	void* u;
} ex;

static const uint8_t wasm_magic[8] = {0, 'a', 's', 'm', 1, 0, 0, 0};

// #region helpers

static int is_b64(int c) {
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' ||
		   c == '/';
}

// a member name stays inside the extraction directory: relative, no `..` component
static int safe_name(const char* s) {
	if (!*s || *s == '/') return 0;
	const char* c = s;
	while (*c) {
		const char* e = strchr(c, '/');
		size_t n = e ? (size_t) (e - c) : strlen(c);
		if (n == 2 && c[0] == '.' && c[1] == '.') return 0;
		if (!e) break;
		c = e + 1;
	}
	return 1;
}

static int run_cap(const char* const* av, dm_buf* out, int* st, dm_error* err) {
	dm_run_opts o = {0};
	o.argv = (char* const*) av, o.out = out, o.stderr_path = "/dev/null";
	o.timeout_ms = 600000, o.out_cap = 64u << 20;
	int rc = dm_run_argv(&o, st, err);
	if (!rc) dm_buf_put(out, "", 1), out->n--;
	return rc;
}

// every line of a listing must be a safe member name; returns the count through *count
static int check_names(const dm_buf* out, size_t* count, dm_error* err) {
	const char* p = out->p ? (const char*) out->p : "";
	const char* end = p + out->n;
	*count = 0;
	while (p < end) {
		const char* eol = memchr(p, '\n', (size_t) (end - p));
		size_t len = (size_t) ((eol ? eol : end) - p);
		if (len) {
			char name[4096];
			if (len >= sizeof name) return dm_err_set(err, DM_EREFUSE, "member name too long");
			memcpy(name, p, len), name[len] = 0;
			if (!safe_name(name)) return dm_err_set(err, DM_EREFUSE, "unsafe member name refused");
			if (++*count > MAX_MEMBERS)
				return dm_err_set(err, DM_ELIMIT, "over %u members", MAX_MEMBERS);
		}
		p = eol ? eol + 1 : end;
	}
	return DM_OK;
}

// true when some listing line starts with one of the characters in `bad`
static int any_line_starts(const dm_buf* out, const char* bad) {
	const char* p = out->p ? (const char*) out->p : "";
	const char* end = p + out->n;
	while (p < end) {
		const char* eol = memchr(p, '\n', (size_t) (end - p));
		if (p < end && *p && strchr(bad, *p) && (eol ? eol : end) > p) return 1;
		p = eol ? eol + 1 : end;
	}
	return 0;
}

static int new_sub(ex* x, char* out, size_t n) {
	snprintf(out, n, "%s/x%llu", x->tmp, (unsigned long long) x->seq++);
	return mkdir(out, 0700);
}

static uint64_t tree_bytes(const char* dir) {
	DIR* d = opendir(dir);
	if (!d) return 0;
	uint64_t sum = 0;
	struct dirent* de;
	while ((de = readdir(d))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
		char full[PATH_MAX];
		snprintf(full, sizeof full, "%s/%s", dir, de->d_name);
		struct stat st;
		if (lstat(full, &st)) continue;
		if (S_ISDIR(st.st_mode))
			sum += tree_bytes(full);
		else if (S_ISREG(st.st_mode))
			sum += (uint64_t) st.st_size;
	}
	closedir(d);
	return sum;
}

static int check_budget(const ex* x, dm_error* err) {
	if (tree_bytes(x->tmp) > (uint64_t) x->max_bytes * 4)
		return dm_err_set(err, DM_ELIMIT, "extracted bytes over max_bytes x 4");
	return DM_OK;
}

// #region bounded extraction

// runs an extractor under prlimit (per-file size cap, 256 open files, no core dumps) in its own
// process group, and kills the group once tmp holds more than max_bytes x 4. The watchdog polls
// every 100 ms, so a bomb can overshoot the cap by what one poll interval writes.
// stdin, when given, is written without blocking inside the watchdog loop (tar -T - reads names)
static int run_bounded(
	const char* const* tool, const ex* x, const dm_buf* in, int* code, dm_error* err
) {
	if (access("/usr/bin/prlimit", X_OK) != 0)
		return dm_err_set(err, DM_ESUB, "prlimit-missing: /usr/bin/prlimit is not installed");
	int64_t cap = x->max_bytes * 4;
	char fs[64];
	snprintf(fs, sizeof fs, "--fsize=%lld", (long long) cap);
	char* av[32];
	int n = 0;
	av[n++] = "/usr/bin/prlimit", av[n++] = fs, av[n++] = "--nofile=256", av[n++] = "--core=0";
	av[n++] = "--";
	for (int i = 0; tool[i]; i++) {
		// a silently cut argv dropped tar's trailing "-T -"
		if (n == 31) return dm_err_set(err, DM_EINVAL, "%s: too many arguments", tool[0]);
		av[n++] = (char*) tool[i];
	}
	av[n] = NULL;

	int pin[2] = {-1, -1};
	if (in && pipe(pin) != 0) return dm_err_set(err, DM_ESUB, "pipe: %s", strerror(errno));
	if (in) signal(SIGPIPE, SIG_IGN);
	posix_spawn_file_actions_t fa;
	posix_spawnattr_t at;
	posix_spawn_file_actions_init(&fa);
	if (in) {
		posix_spawn_file_actions_adddup2(&fa, pin[0], 0);
		posix_spawn_file_actions_addclose(&fa, pin[1]);
	}
	else
		posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	posix_spawnattr_init(&at);
	posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
	posix_spawnattr_setpgroup(&at, 0);
	pid_t pid;
	int sp = posix_spawn(&pid, av[0], &fa, &at, av, environ);
	posix_spawn_file_actions_destroy(&fa);
	posix_spawnattr_destroy(&at);
	if (in) close(pin[0]);
	if (sp) {
		if (in) close(pin[1]);
		return dm_err_set(err, DM_ESUB, "spawn %s: %s", tool[0], strerror(sp));
	}
	size_t sent = 0;
	if (in) fcntl(pin[1], F_SETFL, fcntl(pin[1], F_GETFL) | O_NONBLOCK);

	const struct timespec tick = {0, 100000000};
	int st = 0, bomb = 0;
	for (;;) {
		while (pin[1] >= 0 && sent < in->n) {
			ssize_t w = write(pin[1], in->p + sent, in->n - sent);
			if (w > 0)
				sent += (size_t) w;
			else
				break;
		}
		if (pin[1] >= 0 && (sent == in->n || (errno != EAGAIN && errno != EINTR))) {
			close(pin[1]);
			pin[1] = -1;
		}
		pid_t r = waitpid(pid, &st, WNOHANG);
		if (r == pid) break;
		if (r < 0 && errno != EINTR) {
			kill(-pid, SIGKILL);
			if (pin[1] >= 0) close(pin[1]);
			return dm_err_set(err, DM_ESUB, "wait %s: %s", tool[0], strerror(errno));
		}
		if (tree_bytes(x->tmp) > (uint64_t) cap) {
			bomb = 1;
			kill(-pid, SIGKILL);
			waitpid(pid, &st, 0);
			break;
		}
		nanosleep(&tick, NULL);
	}
	if (pin[1] >= 0) close(pin[1]);
	if (bomb) return dm_err_set(err, DM_ELIMIT, "bomb: %s wrote over max_bytes x 4", tool[0]);
	if (WIFSIGNALED(st) && WTERMSIG(st) == SIGXFSZ)
		return dm_err_set(err, DM_ELIMIT, "bomb: %s wrote a member over max_bytes x 4", tool[0]);
	if (!WIFEXITED(st))
		return dm_err_set(err, DM_ESUB, "%s killed by signal %d", tool[0], WTERMSIG(st));
	*code = WEXITSTATUS(st);
	return DM_OK;
}

// #endregion

// #region listing sizes

static uint64_t sat_add(uint64_t a, uint64_t b) {
	return b > UINT64_MAX - a ? UINT64_MAX : a + b;
}

// reads the digits at p (stopping at end); saturates instead of wrapping
static uint64_t digits_at(const char* p, const char* end, const char** after) {
	uint64_t v = 0;
	while (p < end && *p >= '0' && *p <= '9') {
		int d = *p++ - '0';
		v = v > (UINT64_MAX - (uint64_t) d) / 10 ? UINT64_MAX : v * 10 + (uint64_t) d;
	}
	*after = p;
	return v;
}

// the Length column of `unzip -l`: rows between the first and second dashed rule
static int zip_listed(const dm_buf* out, uint64_t* sum, size_t* count, dm_error* err) {
	const char* p = out->p ? (const char*) out->p : "";
	const char* end = p + out->n;
	int inside = 0;
	*sum = 0, *count = 0;
	while (p < end) {
		const char* eol = memchr(p, '\n', (size_t) (end - p));
		const char* le = eol ? eol : end;
		if (le - p >= 3 && !memcmp(p, "---", 3)) {
			if (inside) break;
			inside = 1;
		}
		else if (inside) {
			const char *d = p, *after;
			while (d < le && *d == ' ') d++;
			if (d < le && *d >= '0' && *d <= '9') {
				*sum = sat_add(*sum, digits_at(d, le, &after));
				(*count)++;
			}
		}
		p = eol ? eol + 1 : end;
	}
	return inside ? DM_OK : dm_err_set(err, DM_ESUB, "unzip -l listing has no rules");
}

// the size column of `tar -tvf` in the GNU layout: mode, owner/group, size, date, time, name
static int tar_listed(const dm_buf* out, uint64_t* sum, size_t* count, dm_error* err) {
	const char* p = out->p ? (const char*) out->p : "";
	const char* end = p + out->n;
	*sum = 0, *count = 0;
	while (p < end) {
		const char* eol = memchr(p, '\n', (size_t) (end - p));
		const char* le = eol ? eol : end;
		// device, fifo and link members write no data (and are never extracted); a device's size
		// column holds "major,minor"
		if (le > p && *p != '-' && *p != 'd')
			(*count)++;
		else if (le > p) {
			const char* c = p;
			while (c < le && *c != ' ') c++; // mode
			while (c < le && *c == ' ') c++;
			while (c < le && *c != ' ') c++; // owner/group
			while (c < le && *c == ' ') c++;
			const char* after;
			uint64_t v = digits_at(c, le, &after);
			if (after == c || (after < le && *after != ' '))
				return dm_err_set(err, DM_ESUB, "tar listing is not in the GNU layout");
			*sum = sat_add(*sum, v);
			(*count)++;
		}
		p = eol ? eol + 1 : end;
	}
	return DM_OK;
}

// the listed total is what extraction would write; refuse before any member is written
static int check_listed(const ex* x, uint64_t sum, size_t count, dm_error* err) {
	if (count > MAX_MEMBERS) return dm_err_set(err, DM_ELIMIT, "over %u members", MAX_MEMBERS);
	if (sum > (uint64_t) x->max_bytes * 4)
		return dm_err_set(err, DM_ELIMIT, "bomb: listed bytes over max_bytes x 4");
	return DM_OK;
}

// #endregion

static void origin_join(char* out, const char* origin, const char* part) {
	snprintf(out, ORIGIN_MAX, "%s!%s", origin, part);
}

// #endregion

// #region dispatch

static int process_file(ex* x, const char* path, const char* origin, int depth, dm_error* err);

static int process_dir(
	ex* x, const char* dir, const char* rel, const char* origin, int depth, dm_error* err
) {
	DIR* d = opendir(dir);
	if (!d) return dm_err_set(err, DM_EIO, "opendir %s: %s", dir, strerror(errno));
	int rc = DM_OK;
	struct dirent* de;
	while (!rc && (de = readdir(d))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
		char full[PATH_MAX], relp[ORIGIN_MAX], org[ORIGIN_MAX];
		snprintf(full, sizeof full, "%s/%s", dir, de->d_name);
		if (rel[0])
			snprintf(relp, sizeof relp, "%s/%s", rel, de->d_name);
		else
			snprintf(relp, sizeof relp, "%s", de->d_name);
		struct stat st;
		if (lstat(full, &st)) continue;
		if (S_ISDIR(st.st_mode))
			rc = process_dir(x, full, relp, origin, depth, err);
		else if (S_ISREG(st.st_mode)) {
			origin_join(org, origin, relp);
			rc = process_file(x, full, org, depth, err);
		}
	}
	closedir(d);
	return rc;
}

// extracted members are processed at depth + 1; the caller has checked the depth limit
static int archive_zip(ex* x, const char* path, const char* origin, int depth, dm_error* err) {
	dm_buf out = {0};
	int st = 0, rc;
	const char* lst[] = {"unzip", "-Z1", path, NULL};
	if ((rc = run_cap(lst, &out, &st, err))) goto done;
	if (st) {
		rc = dm_err_set(err, DM_ESUB, "unzip -Z1 exit %d", st);
		goto done;
	}
	size_t count;
	if ((rc = check_names(&out, &count, err))) goto done;
	dm_buf_free(&out);
	const char* ll[] = {"unzip", "-Zl", path, NULL};
	if ((rc = run_cap(ll, &out, &st, err))) goto done;
	if (any_line_starts(&out, "l")) {
		rc = dm_err_set(err, DM_EREFUSE, "zip with a symlink member refused");
		goto done;
	}
	dm_buf_free(&out);
	const char* sz[] = {"unzip", "-l", path, NULL};
	if ((rc = run_cap(sz, &out, &st, err))) goto done;
	if (st) {
		rc = dm_err_set(err, DM_ESUB, "unzip -l exit %d", st);
		goto done;
	}
	uint64_t listed;
	if ((rc = zip_listed(&out, &listed, &count, err))) goto done;
	if ((rc = check_listed(x, listed, count, err))) goto done;
	char sub[PATH_MAX];
	if (new_sub(x, sub, sizeof sub)) {
		rc = dm_err_set(err, DM_EIO, "mkdir %s: %s", sub, strerror(errno));
		goto done;
	}
	const char* ex_av[] = {"unzip", "-qq", "-n", "-d", sub, path, NULL};
	if ((rc = run_bounded(ex_av, x, NULL, &st, err))) goto done;
	if (st > 1) {
		rc = dm_err_set(err, DM_ESUB, "unzip exit %d", st);
		goto done;
	}
	if ((rc = check_budget(x, err))) goto done;
	rc = process_dir(x, sub, "", origin, depth + 1, err);
done:
	dm_buf_free(&out);
	return rc;
}

// the -tf names whose -tvf line is a regular file (-) or a directory (d), one per line, into keep:
// no link, device or fifo is ever written
static int keep_plain(const dm_buf* names, const dm_buf* verbose, dm_buf* keep, dm_error* err) {
	const char *n = names->p ? (const char*) names->p : "", *ne = n + names->n;
	const char *v = verbose->p ? (const char*) verbose->p : "", *ve = v + verbose->n;
	while (n < ne && v < ve) {
		const char *nl = memchr(n, '\n', (size_t) (ne - n)),
				   *vl = memchr(v, '\n', (size_t) (ve - v));
		const char *nend = nl ? nl : ne, *vend = vl ? vl : ve;
		if ((*v == '-' || *v == 'd') && nend > n &&
			(dm_buf_put(keep, n, (size_t) (nend - n)) || dm_buf_put(keep, "\n", 1)))
			return dm_err_set(err, DM_ENOMEM, "out of memory");
		n = nl ? nl + 1 : ne;
		v = vl ? vl + 1 : ve;
	}
	if ((n < ne) != (v < ve))
		return dm_err_set(err, DM_ESUB, "tar listings disagree on the member count");
	if (!keep->n) return dm_err_set(err, DM_EREFUSE, "tar holds no regular file");
	return DM_OK;
}

static int archive_tar(ex* x, const char* path, const char* origin, int depth, dm_error* err) {
	dm_buf names = {0}, keep = {0};
	dm_buf out = {0};
	int st = 0, rc;
	const char* lst[] = {"tar", "-tf", path, NULL};
	if ((rc = run_cap(lst, &out, &st, err))) goto done;
	if (st) {
		rc = dm_err_set(err, DM_ESUB, "tar -t exit %d", st);
		goto done;
	}
	size_t count;
	if ((rc = check_names(&out, &count, err))) goto done;
	dm_buf_free(&out);
	const char* nm[] = {"tar", "-tf", path, NULL};
	if ((rc = run_cap(nm, &names, &st, err))) goto done;
	const char* tv[] = {"tar", "-tvf", path, NULL};
	if ((rc = run_cap(tv, &out, &st, err))) goto done;
	// conda packages carry .so version links and CPython's test tars carry devices; refusing the
	// archive lost their wasm. Line i of -tvf and of -tf describe member i, so only regular files
	// and directories go to tar -T
	if (any_line_starts(&out, "lhcbpsCMVN") && (rc = keep_plain(&names, &out, &keep, err)))
		goto done;
	uint64_t listed;
	if ((rc = tar_listed(&out, &listed, &count, err))) goto done;
	if ((rc = check_listed(x, listed, count, err))) goto done;
	char sub[PATH_MAX];
	if (new_sub(x, sub, sizeof sub)) {
		rc = dm_err_set(err, DM_EIO, "mkdir %s: %s", sub, strerror(errno));
		goto done;
	}
	const char* xv[] = {"tar", "-xf", path, "-C", sub, "--no-same-owner", "--no-same-permissions",
						NULL};
	const char* xl[] = {
		"tar",
		"-xf",
		path,
		"-C",
		sub,
		"--no-same-owner",
		"--no-same-permissions",
		"--no-recursion",
		"--verbatim-files-from",
		"-T",
		"-",
		NULL
	};
	if ((rc = run_bounded(keep.n ? xl : xv, x, keep.n ? &keep : NULL, &st, err))) goto done;
	if (st) {
		rc = dm_err_set(err, DM_ESUB, "tar -x exit %d", st);
		goto done;
	}
	if ((rc = check_budget(x, err))) goto done;
	rc = process_dir(x, sub, "", origin, depth + 1, err);
done:
	dm_buf_free(&out);
	dm_buf_free(&names);
	dm_buf_free(&keep);
	return rc;
}

// 7z lists entries after the dashed separator; `Path =` lines before it name the archive
static int archive_7z(ex* x, const char* path, const char* origin, int depth, dm_error* err) {
	if (access("/usr/bin/7z", X_OK) != 0)
		return dm_err_set(err, DM_ESUB, "7z-missing: /usr/bin/7z is not installed");
	dm_buf out = {0};
	int st = 0, rc;
	const char* lst[] = {"/usr/bin/7z", "l", "-slt", path, NULL};
	if ((rc = run_cap(lst, &out, &st, err))) goto done;
	if (st) {
		rc = dm_err_set(err, DM_ESUB, "7z l exit %d", st);
		goto done;
	}

	// entries follow the separator line; check their names and link attributes
	const char* p = (const char*) out.p;
	int in_entries = 0;
	size_t count = 0;
	uint64_t listed = 0;
	while (p && *p) {
		const char* eol = strchr(p, '\n');
		size_t len = (size_t) ((eol ? eol : p + strlen(p)) - p);
		char line[4096];
		if (len >= sizeof line) {
			rc = dm_err_set(err, DM_EREFUSE, "7z listing line too long");
			goto done;
		}
		{
			memcpy(line, p, len), line[len] = 0;
			if (!strncmp(line, "----------", 10))
				in_entries = 1;
			else if (in_entries && !strncmp(line, "Path = ", 7)) {
				if (!safe_name(line + 7)) {
					rc = dm_err_set(err, DM_EREFUSE, "unsafe 7z member name refused");
					goto done;
				}
				if (++count > MAX_MEMBERS) {
					rc = dm_err_set(err, DM_ELIMIT, "over %u members", MAX_MEMBERS);
					goto done;
				}
			}
			else if (in_entries && !strncmp(line, "Size = ", 7)) {
				listed = sat_add(listed, strtoull(line + 7, NULL, 10));
			}
			else if (
				in_entries && (!strncmp(line, "Symbolic Link", 13) ||
							   (!strncmp(line, "Attributes = ", 13) && strstr(line + 13, " l")))
			) {
				rc = dm_err_set(err, DM_EREFUSE, "7z with a symlink member refused");
				goto done;
			}
		}
		p = eol ? eol + 1 : NULL;
	}
	if ((rc = check_listed(x, listed, count, err))) goto done;
	char sub[PATH_MAX], dash[PATH_MAX + 4];
	if (new_sub(x, sub, sizeof sub)) {
		rc = dm_err_set(err, DM_EIO, "mkdir %s: %s", sub, strerror(errno));
		goto done;
	}
	snprintf(dash, sizeof dash, "-o%s", sub);
	const char* xv[] = {"/usr/bin/7z", "x", dash, "-y", path, NULL};
	if ((rc = run_bounded(xv, x, NULL, &st, err))) goto done;
	if (st) {
		rc = dm_err_set(err, DM_ESUB, "7z x exit %d", st);
		goto done;
	}
	if ((rc = check_budget(x, err))) goto done;
	rc = process_dir(x, sub, "", origin, depth + 1, err);
done:
	dm_buf_free(&out);
	return rc;
}

static int write_all(int fd, const char* p, size_t n) {
	while (n) {
		ssize_t w = write(fd, p, n);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) return -1;
		p += w, n -= (size_t) w;
	}
	return 0;
}

// runs `tool -dc` with the file on stdin and copies its stdout into outp; the copy stops and the
// child is killed once the output would pass cap, so a bomb never writes more than cap bytes
static int stream_to_file(
	const char* tool, const char* in, const char* outp, uint64_t cap, dm_error* err
) {
	int pfd[2];
	if (pipe2(pfd, O_CLOEXEC)) return dm_err_set(err, DM_ESUB, "pipe: %s", strerror(errno));
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, in, O_RDONLY, 0);
	posix_spawn_file_actions_adddup2(&fa, pfd[1], 1);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	char* const av[] = {(char*) tool, "-dc", NULL};
	pid_t pid;
	int sp = posix_spawnp(&pid, tool, &fa, NULL, av, environ);
	posix_spawn_file_actions_destroy(&fa);
	close(pfd[1]);
	if (sp) {
		close(pfd[0]);
		return dm_err_set(err, DM_ESUB, "spawn %s: %s", tool, strerror(sp));
	}
	int ofd = open(outp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (ofd < 0) {
		close(pfd[0]);
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
		return dm_err_set(err, DM_EIO, "open %s: %s", outp, strerror(errno));
	}
	int rc = DM_OK;
	uint64_t total = 0;
	char buf[65536];
	for (;;) {
		ssize_t r = read(pfd[0], buf, sizeof buf);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) break;
		size_t take = (size_t) r;
		int over = (uint64_t) r > cap - total;
		if (over) take = (size_t) (cap - total);
		if (write_all(ofd, buf, take)) {
			rc = dm_err_set(err, DM_EIO, "write %s: %s", outp, strerror(errno));
			break;
		}
		total += take;
		if (over) {
			rc = dm_err_set(err, DM_ELIMIT, "bomb: %s output over max_bytes x 4", tool);
			break;
		}
	}
	close(pfd[0]);
	close(ofd);
	if (rc) kill(pid, SIGKILL);
	int st = 0;
	waitpid(pid, &st, 0);
	if (rc) return rc;
	if (!WIFEXITED(st) || WEXITSTATUS(st)) return dm_err_set(err, DM_ESUB, "%s -dc failed", tool);
	return DM_OK;
}

// gzip, xz, bzip2 and zstd streams: the decoded file is one more layer at depth + 1
static int decompress(
	ex* x, const char* path, const char* origin, int depth, const char* tool, dm_error* err
) {
	char outp[PATH_MAX];
	snprintf(outp, sizeof outp, "%s/x%llu.dec", x->tmp, (unsigned long long) x->seq++);
	int rc = stream_to_file(tool, path, outp, (uint64_t) x->max_bytes * 4, err);
	if (rc) return rc;
	if ((rc = check_budget(x, err))) return rc;
	char org[ORIGIN_MAX];
	origin_join(org, origin, tool);
	return process_file(x, outp, org, depth + 1, err);
}

// the 12-byte or longer CRX header is stripped; the zip inside is one more layer
static int crx_to_zip(ex* x, const char* path, const char* origin, int depth, dm_error* err) {
	dm_buf b = {0};
	int rc = dm_read_file(path, &b, (size_t) x->max_bytes, err);
	if (rc) goto done;
	const uint8_t* p = b.p;
	uint32_t ver = p[4] | p[5] << 8 | p[6] << 16 | (uint32_t) p[7] << 24;
	uint64_t off = 0;
	if (ver == 2 && b.n >= 16) {
		uint64_t pk = p[8] | p[9] << 8 | p[10] << 16 | (uint64_t) p[11] << 24;
		uint64_t sig = p[12] | p[13] << 8 | p[14] << 16 | (uint64_t) p[15] << 24;
		off = 16 + pk + sig;
	}
	else if (ver == 3 && b.n >= 12) {
		uint64_t hl = p[8] | p[9] << 8 | p[10] << 16 | (uint64_t) p[11] << 24;
		off = 12 + hl;
	}
	else {
		rc = dm_err_set(err, DM_EINVAL, "crx version %u not supported", ver);
		goto done;
	}
	if (off >= b.n) {
		rc = dm_err_set(err, DM_EINVAL, "crx header runs past the file");
		goto done;
	}
	char zp[PATH_MAX];
	snprintf(zp, sizeof zp, "%s/x%llu.zip", x->tmp, (unsigned long long) x->seq++);
	if ((rc = dm_write_file(zp, p + off, b.n - off, err))) goto done;
	char org[ORIGIN_MAX];
	origin_join(org, origin, "crx");
	rc = process_file(x, zp, org, depth + 1, err);
done:
	dm_buf_free(&b);
	return rc;
}

// the wasm magic as base64 where the decoded stream holds it at byte offset 0, 1 or 2 (the
// group before offsets 1 and 2 holds the lead bytes, so the decode starts `back` chars earlier)
static const struct b64pat {
	const char* text;
	int off, back;
} b64pats[] = {
	{"AGFzbQ", 0, 0},
	{"c20BAAAA", 1, 4},
	{"YXNtAQAA", 2, 4},
};
static const char data_uri[] = "data:application/wasm;base64,";

static size_t b64_decode(const char* p, const char* end, uint8_t* out) {
	uint32_t acc = 0;
	int bits = 0;
	size_t o = 0;
	for (; p < end && is_b64(*p); p++) {
		int c = *p, v;
		if (c >= 'A' && c <= 'Z')
			v = c - 'A';
		else if (c >= 'a' && c <= 'z')
			v = c - 'a' + 26;
		else if (c >= '0' && c <= '9')
			v = c - '0' + 52;
		else
			v = c == '+' ? 62 : 63;
		acc = acc << 6 | (uint32_t) v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out[o++] = (uint8_t) (acc >> bits);
		}
	}
	return o;
}

// base64 runs that start with the wasm magic, and data: URIs, in any file without NUL bytes
static int scan_base64(ex* x, const char* path, const char* origin, dm_error* err) {
	dm_buf b = {0};
	int rc = dm_read_file(path, &b, (size_t) x->max_bytes, err);
	if (rc) {
		dm_buf_free(&b);
		return rc == DM_ELIMIT ? DM_OK : rc;
	}
	dm_buf_put(&b, "", 1), b.n--;
	const char* base = (const char*) b.p;
	const char* end = base + b.n;
	for (const char* s = base; s < end && !rc;) {
		const char* hit = NULL;
		int pat = -1; // -1: data URI, else an index into b64pats
		for (int i = 0; i < 3; i++) {
			const char* m = memmem(s, (size_t) (end - s), b64pats[i].text, strlen(b64pats[i].text));
			if (m && (!hit || m < hit)) hit = m, pat = i;
		}
		const char* u = memmem(s, (size_t) (end - s), data_uri, sizeof data_uri - 1);
		if (u && (!hit || u < hit)) hit = u, pat = -1;
		if (!hit) break;
		const char* run = hit;
		int off = 0;
		if (pat < 0)
			run = hit + sizeof data_uri - 1;
		else {
			off = b64pats[pat].off;
			if (hit - base < b64pats[pat].back) {
				s = hit + 1;
				continue;
			}
			run = hit - b64pats[pat].back;
		}
		const char* r = run;
		while (r < end && is_b64(*r)) r++;
		uint8_t* dec = malloc((size_t) (r - run) / 4 * 3 + 3);
		if (!dec) {
			rc = dm_err_set(err, DM_ENOMEM, "out of memory");
			break;
		}
		size_t o = b64_decode(run, r, dec);
		if (o >= (size_t) off + 8 && !memcmp(dec + off, wasm_magic, 8) &&
			o - (size_t) off <= (size_t) x->max_bytes) {
			char org[ORIGIN_MAX];
			snprintf(org, sizeof org, "%s!base64@%zu", origin, (size_t) (run - base));
			rc = x->emit(x->u, dec + off, o - (size_t) off, org);
		}
		free(dec);
		s = r > hit ? r : hit + 1;
	}
	dm_buf_free(&b);
	return rc;
}

// #region webc

// webc v2 and v3: magic, version, then an index section (tag, u64 length, CBOR). The index
// names the
// atoms section, a tagged envelope holding a directory header and the file data. v3 adds a sha256
// to each envelope and 24 timestamp bytes to each header entry; the layout is from the webc 6.0.0
// crate (src/v2/read, src/v3/read).
#define WEBC_TAG_DIR 30
#define WEBC_TAG_FILE 31
#define WEBC_TAG_INDEX 2
#define WEBC_TAG_ATOMS 3
#define WEBC_MAX_DEPTH 16

static const uint8_t webc_magic[5] = {0, 'w', 'e', 'b', 'c'};

// a skipped item is written to extract.skips so the count is kept, not lost
static void extract_skip(const ex* x, const char* what, const char* origin) {
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s/extract.skips", x->tmp);
	FILE* f = fopen(p, "a");
	if (!f) return;
	fprintf(f, "%s\t%s\n", what, origin);
	fclose(f);
}

typedef struct cur {
	const uint8_t* p;
	size_t n;
} cur;

static int cur_take(cur* c, size_t k, const uint8_t** out) {
	if (k > c->n) return 0;
	*out = c->p;
	c->p += k, c->n -= k;
	return 1;
}

static int cur_u64(cur* c, uint64_t* v) {
	const uint8_t* q;
	if (!cur_take(c, 8, &q)) return 0;
	*v = 0;
	for (int i = 7; i >= 0; i--) *v = *v << 8 | q[i];
	return 1;
}

// one CBOR item head; indefinite lengths and reserved additional info are refused
static int cbor_head(cur* c, int* major, uint64_t* arg) {
	const uint8_t* q;
	if (!cur_take(c, 1, &q)) return 0;
	int ai = q[0] & 31;
	*major = q[0] >> 5;
	if (ai < 24) {
		*arg = (uint64_t) ai;
		return 1;
	}
	if (ai > 27) return 0;
	size_t k = (size_t) 1 << (ai - 24);
	if (!cur_take(c, k, &q)) return 0;
	*arg = 0;
	for (size_t i = 0; i < k; i++) *arg = *arg << 8 | q[i];
	return 1;
}

// skips one item; every item is at least one byte, so a count above the bytes left is malformed
static int cbor_skip(cur* c, int depth) {
	if (depth > WEBC_MAX_DEPTH) return 0;
	int major;
	uint64_t arg;
	if (!cbor_head(c, &major, &arg)) return 0;
	switch (major) {
		case 0:
		case 1:
		case 7: return 1;
		case 2:
		case 3:
			if (arg > c->n) return 0;
			c->p += arg, c->n -= (size_t) arg;
			return 1;
		case 4:
			if (arg > c->n) return 0;
			for (uint64_t i = 0; i < arg; i++)
				if (!cbor_skip(c, depth + 1)) return 0;
			return 1;
		case 5:
			if (arg > c->n / 2) return 0;
			for (uint64_t i = 0; i < arg * 2; i++)
				if (!cbor_skip(c, depth + 1)) return 0;
			return 1;
		case 6: return cbor_skip(c, depth + 1);
	}
	return 0;
}

// the unsigned integer at a path of text keys through nested maps: 1 found, 0 absent, -1 malformed
static int cbor_find(cur c, const char* const* path, int np, int depth, uint64_t* out) {
	if (depth > WEBC_MAX_DEPTH) return -1;
	int major;
	uint64_t arg;
	if (!np) {
		if (!cbor_head(&c, &major, &arg) || major != 0) return -1;
		*out = arg;
		return 1;
	}
	if (!cbor_head(&c, &major, &arg) || major != 5 || arg > c.n / 2) return -1;
	for (uint64_t i = 0; i < arg; i++) {
		int km;
		uint64_t kl;
		if (!cbor_head(&c, &km, &kl) || km != 3 || kl > c.n) return -1;
		const uint8_t* kp = c.p;
		c.p += kl, c.n -= kl;
		size_t want = strlen(path[0]);
		if (kl == want && !memcmp(kp, path[0], want))
			return cbor_find(c, path + 1, np - 1, depth + 1, out);
		if (!cbor_skip(&c, depth + 1)) return -1;
	}
	return 0;
}

typedef struct webc_walk {
	ex* x;
	int v3;
	const uint8_t *hdr, *dat;
	size_t hn, dn;
	const char* origin;
	size_t atoms;
	dm_error* err;
} webc_walk;

// header entries are read at an offset into the header; the root is at offset 0
static int webc_dir(webc_walk* w, size_t off, const char* prefix, int depth) {
	if (depth > WEBC_MAX_DEPTH) return DM_ESUB;
	cur h = {w->hdr + off, w->hn - off};
	const uint8_t* q;
	uint64_t len;
	if (!cur_take(&h, 1, &q) || q[0] != WEBC_TAG_DIR || !cur_u64(&h, &len) || len > h.n)
		return dm_err_set(w->err, DM_EINVAL, "webc directory header is malformed");
	cur e = {h.p, (size_t) len};
	if (w->v3 && !cur_take(&e, 56, &q)) return dm_err_set(w->err, DM_EINVAL, "webc dir short");
	while (e.n) {
		uint64_t child, nl;
		if (!cur_u64(&e, &child)) return dm_err_set(w->err, DM_EINVAL, "webc entry short");
		if (w->v3 && !cur_take(&e, 32, &q)) return dm_err_set(w->err, DM_EINVAL, "webc entry");
		if (!cur_u64(&e, &nl) || nl > e.n)
			return dm_err_set(w->err, DM_EINVAL, "webc entry name past the header");
		const char* name = (const char*) e.p;
		e.p += nl, e.n -= (size_t) nl;
		if (child >= w->hn || nl > 4096)
			return dm_err_set(w->err, DM_EINVAL, "webc entry past the header");
		char path[ORIGIN_MAX];
		snprintf(path, sizeof path, "%s%s%.*s", prefix, *prefix ? "/" : "", (int) nl, name);
		if (w->hdr[child] == WEBC_TAG_DIR) {
			int rc = webc_dir(w, (size_t) child, path, depth + 1);
			if (rc) return rc;
			continue;
		}
		if (w->hdr[child] != WEBC_TAG_FILE)
			return dm_err_set(w->err, DM_EINVAL, "webc header tag %u", w->hdr[child]);
		cur f = {w->hdr + child + 1, w->hn - child - 1};
		uint64_t start, end;
		if (!cur_u64(&f, &start) || !cur_u64(&f, &end) || !cur_take(&f, 32, &q))
			return dm_err_set(w->err, DM_EINVAL, "webc file entry short");
		if (start > end || end > w->dn)
			return dm_err_set(w->err, DM_EINVAL, "webc file %s past the data", path);
		const uint8_t* data = w->dat + start;
		size_t len_f = (size_t) (end - start);
		if (len_f < 4 || memcmp(data, wasm_magic, 4)) continue;
		uint8_t sum[32];
		dm_sha256(data, len_f, sum);
		char org[ORIGIN_MAX];
		origin_join(org, w->origin, path);
		if (memcmp(sum, q, 32)) {
			extract_skip(w->x, "webc-checksum", org);
			continue;
		}
		if (++w->atoms > MAX_MEMBERS)
			return dm_err_set(w->err, DM_ELIMIT, "webc has too many atoms");
		int rc = w->x->emit(w->x->u, data, len_f, org);
		if (rc) return rc;
	}
	return DM_OK;
}

static int webc_atoms(ex* x, const char* path, const char* origin, dm_error* err) {
	dm_buf b = {0};
	int rc = dm_read_file(path, &b, (size_t) x->max_bytes, err);
	if (rc) {
		dm_buf_free(&b);
		return rc;
	}
	cur c = {b.p, b.n};
	const uint8_t* q;
	int v2, v3;
	if (!cur_take(&c, 8, &q))
		rc = dm_err_set(err, DM_EINVAL, "webc shorter than its header");
	else if (memcmp(q, webc_magic, 5))
		rc = dm_err_set(err, DM_EINVAL, "not a webc file");
	else {
		v2 = !memcmp(q + 5, "002", 3);
		v3 = !memcmp(q + 5, "003", 3);
		if (!v2 && !v3) rc = dm_err_set(err, DM_ENOTSUP, "webc version %.3s not read", q + 5);
	}
	if (rc) goto done;

	// index
	uint64_t ilen;
	if (!cur_take(&c, 1, &q) || q[0] != WEBC_TAG_INDEX || !cur_u64(&c, &ilen) || ilen > c.n) {
		rc = dm_err_set(err, DM_EINVAL, "webc index is missing or truncated");
		goto done;
	}
	cur idx = {c.p, (size_t) ilen};
	const char *sp[] = {"atoms", "span", "start"}, *ln[] = {"atoms", "span", "len"};
	uint64_t start, alen;
	if (cbor_find(idx, sp, 3, 0, &start) != 1 || cbor_find(idx, ln, 3, 0, &alen) != 1) {
		rc = dm_err_set(err, DM_EINVAL, "webc index has no atoms span");
		goto done;
	}
	if (alen == 0) goto done;
	if (start >= b.n || alen > b.n - start) {
		rc = dm_err_set(err, DM_EINVAL, "webc atoms section is past the end of the file");
		goto done;
	}

	// atoms envelope: tag, sha256 (v3 only), u64 length, then header and data, each length-prefixed
	cur s = {b.p + start, (size_t) alen};
	uint64_t slen, hl, dl;
	if (!cur_take(&s, 1, &q) || q[0] != WEBC_TAG_ATOMS) {
		rc = dm_err_set(err, DM_EINVAL, "webc atoms tag is wrong");
		goto done;
	}
	if (v3 && !cur_take(&s, 32, &q)) {
		rc = dm_err_set(err, DM_EINVAL, "webc atoms envelope is short");
		goto done;
	}
	if (!cur_u64(&s, &slen) || slen > s.n) {
		rc = dm_err_set(err, DM_EINVAL, "webc atoms length is past the envelope");
		goto done;
	}
	cur vol = {s.p, (size_t) slen};
	if (!cur_u64(&vol, &hl) || hl > vol.n) {
		rc = dm_err_set(err, DM_EINVAL, "webc atoms header is past the section");
		goto done;
	}
	const uint8_t* hdr = vol.p;
	vol.p += hl, vol.n -= (size_t) hl;
	if (!cur_u64(&vol, &dl) || dl > vol.n) {
		rc = dm_err_set(err, DM_EINVAL, "webc atoms data is past the section");
		goto done;
	}
	webc_walk w = {x, v3, hdr, vol.p, (size_t) hl, (size_t) dl, origin, 0, err};
	rc = webc_dir(&w, 0, "atoms", 0);

done:
	dm_buf_free(&b);
	return rc;
}

// #endregion

static int archive_magic(const uint8_t* h, size_t n) {
	return (n >= 4 && (!memcmp(h, "PK\3\4", 4) || !memcmp(h, "\x28\xb5\x2f\xfd", 4))) ||
		   (n >= 16 && !memcmp(h, "Cr24", 4)) || (n >= 2 && h[0] == 0x1f && h[1] == 0x8b) ||
		   (n >= 6 &&
			(!memcmp(h, "\xfd\x37\x7a\x58\x5a\x00", 6) || !memcmp(h, "7z\xbc\xaf\x27\x1c", 6))) ||
		   (n >= 3 && !memcmp(h, "BZh", 3)) || (n >= 262 && !memcmp(h + 257, "ustar", 5));
}

// an archive below MAX_DEPTH is not opened; the skip is recorded so it is counted, not lost
// an archive inside the artifact that a tool rejects, that is refused for unsafe members or whose
// listing does not parse is skipped with a note; one of CPython's deliberately broken test tars
// failed the whole pyodide wheel around it. Bombs and I/O errors still end the artifact
static int nested(ex* x, int depth, const char* origin, int rc, dm_error* err) {
	if (depth == 0 || (rc != DM_ESUB && rc != DM_EREFUSE && rc != DM_EINVAL)) return rc;
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s/extract.skips", x->tmp);
	FILE* f = fopen(p, "a");
	if (f) {
		fprintf(f, "nested-archive\t%s\t%s\n", origin, err->msg);
		fclose(f);
	}
	return DM_OK;
}

static void skip_depth(ex* x, const char* origin) {
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s/extract.skips", x->tmp);
	FILE* f = fopen(p, "a");
	if (!f) return;
	fprintf(f, "depth-limit\t%s\n", origin);
	fclose(f);
}

static int process_file(ex* x, const char* path, const char* origin, int depth, dm_error* err) {
	struct stat sb;
	if (lstat(path, &sb) || !S_ISREG(sb.st_mode)) return DM_OK;
	FILE* f = fopen(path, "rb");
	if (!f) return dm_err_set(err, DM_EIO, "open %s: %s", path, strerror(errno));
	uint8_t head[4096];
	size_t n = fread(head, 1, sizeof head, f);
	fclose(f);
	int archive_ok = depth < MAX_DEPTH;
	int rc = DM_OK;

	if (n >= 8 && !memcmp(head, wasm_magic, 8)) {
		if (sb.st_size > x->max_bytes) return DM_OK;
		dm_buf b = {0};
		if ((rc = dm_read_file(path, &b, (size_t) x->max_bytes, err))) {
			dm_buf_free(&b);
			return rc;
		}
		rc = x->emit(x->u, b.p, b.n, origin);
		dm_buf_free(&b);
		return rc;
	}
	if (n >= 8 && !memcmp(head, webc_magic, 5)) return webc_atoms(x, path, origin, err);
	if (!archive_ok && archive_magic(head, n)) {
		skip_depth(x, origin);
		return DM_OK;
	}
	if (n >= 4 && !memcmp(head, "PK\3\4", 4))
		return archive_ok ? nested(x, depth, origin, archive_zip(x, path, origin, depth, err), err)
						  : DM_OK;
	if (n >= 16 && !memcmp(head, "Cr24", 4))
		return archive_ok ? nested(x, depth, origin, crx_to_zip(x, path, origin, depth, err), err)
						  : DM_OK;
	if (n >= 2 && head[0] == 0x1f && head[1] == 0x8b)
		return archive_ok ? decompress(x, path, origin, depth, "gzip", err) : DM_OK;
	if (n >= 4 && !memcmp(head, "\x28\xb5\x2f\xfd", 4))
		return archive_ok ? decompress(x, path, origin, depth, "zstd", err) : DM_OK;
	if (n >= 6 && !memcmp(head, "\xfd\x37\x7a\x58\x5a\x00", 6))
		return archive_ok ? decompress(x, path, origin, depth, "xz", err) : DM_OK;
	if (n >= 3 && !memcmp(head, "BZh", 3))
		return archive_ok ? decompress(x, path, origin, depth, "bzip2", err) : DM_OK;
	if (n >= 6 && !memcmp(head, "7z\xbc\xaf\x27\x1c", 6))
		return archive_ok ? nested(x, depth, origin, archive_7z(x, path, origin, depth, err), err)
						  : DM_OK;
	if (n >= 262 && !memcmp(head + 257, "ustar", 5))
		return archive_ok ? nested(x, depth, origin, archive_tar(x, path, origin, depth, err), err)
						  : DM_OK;

	if (memchr(head, 0, n)) return DM_OK;
	return scan_base64(x, path, origin, err);
}

// #endregion

// #region entry

int dm_extract(
	const char* artifact, const char* hint, const char* tmp_dir, int64_t max_bytes,
	dm_wasm_emit emit, void* u, dm_error* err
) {
	if (!artifact || !tmp_dir || !emit || max_bytes <= 0)
		return dm_err_set(err, DM_EINVAL, "null argument or no byte cap");
	size_t an = strlen(artifact);
	if ((an > 3 && !strcmp(artifact + an - 3, ".br")) || (hint && !strcmp(hint, "br")))
		return dm_err_set(err, DM_ENOTSUP, "brotli: no decoder present");
	ex x = {tmp_dir, max_bytes, 0, emit, u};
	const char* base = strrchr(artifact, '/');
	return process_file(&x, artifact, base ? base + 1 : artifact, 0, err);
}

// #endregion
