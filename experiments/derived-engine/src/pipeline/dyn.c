#define _XOPEN_SOURCE 700

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "dynq.h"
#include "engine.h"

extern char** environ;

#ifndef DM_DYN_NAME_PREFIX
	#define DM_DYN_NAME_PREFIX "derived-dyn-"
#endif

#define DYN_MAX_MODULE (512ull << 20)
#define DYN_STDERR_CAP 4096
#define DYN_INPUT_BYTES 4096

// set by tests to shorten the docker-level kill; 0 means timeout_s + 10
static int kill_after_s;

// container names; up to dyn_parallel jobs name containers at once
static unsigned long seq_ctr;

static unsigned long next_seq(void) {
	return __atomic_add_fetch(&seq_ctr, 1, __ATOMIC_RELAXED);
}

// #region argv

typedef struct argv_t {
	char** v;
	size_t n, cap;
} argv_t;

static int av_add(argv_t* a, const char* s) {
	if (a->n + 2 > a->cap) {
		size_t cap = a->cap ? a->cap * 2 : 32;
		char** q = realloc(a->v, cap * sizeof *q);
		if (!q) return DM_ENOMEM;
		a->v = q;
		a->cap = cap;
	}
	a->v[a->n] = strdup(s);
	if (!a->v[a->n]) return DM_ENOMEM;
	a->v[++a->n] = NULL;
	return DM_OK;
}

static int av_addf(argv_t* a, const char* fmt, ...) {
	char tmp[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(tmp, sizeof tmp, fmt, ap);
	va_end(ap);
	return av_add(a, tmp);
}

static void av_free(argv_t* a) {
	for (size_t i = 0; i < a->n; i++) free(a->v[i]);
	free(a->v);
	memset(a, 0, sizeof *a);
}

// #endregion

// #region module scan

typedef struct dm_export {
	const uint8_t* name;
	uint32_t nlen;
	uint8_t kind; // 0 func, 1 table, 2 memory, 3 global
	uint32_t index;
} dm_export;

typedef struct dm_scan {
	uint32_t* ftype; // type index of each function, imports first
	size_t nfunc;
	uint32_t* nparams; // parameter count of each type
	size_t ntypes;
	dm_export* exp;
	size_t nexp;
	size_t nimports;
	int wasi_only;
	int has_mem;
	uint64_t mem_min;  // pages of memory 0
	unsigned env_mask; // DM_ENV_* from the wasi imports
} dm_scan;

typedef enum dm_run
{
	RUN_NONE,
	RUN_COMMAND,
	RUN_REACTOR,
	RUN_INVOKE
} dm_run;

typedef struct rd {
	const uint8_t* p;
	size_t n, pos;
} rd;

static int r_u8(rd* r, uint8_t* v) {
	if (r->pos >= r->n) return DM_EINVAL;
	*v = r->p[r->pos++];
	return DM_OK;
}

static int r_uleb(rd* r, uint64_t* v) {
	uint64_t x = 0;
	for (unsigned shift = 0;; shift += 7) {
		uint8_t b;
		if (r_u8(r, &b)) return DM_EINVAL;
		if (shift == 63 ? (b & 0x7e) : shift > 63) return DM_EINVAL;
		x |= (uint64_t) (b & 0x7f) << shift;
		if (!(b & 0x80)) break;
	}
	*v = x;
	return DM_OK;
}

static int r_bytes(rd* r, uint64_t n, const uint8_t** p) {
	if (n > r->n - r->pos) return DM_EINVAL;
	*p = r->p + r->pos;
	r->pos += (size_t) n;
	return DM_OK;
}

// skips one value type; reference types carry a heap type after the prefix byte
static int r_valtype(rd* r) {
	uint8_t b;
	if (r_u8(r, &b)) return DM_EINVAL;
	if (b != 0x63 && b != 0x64) return DM_OK;
	for (;;) { // heap type: one signed LEB128
		uint8_t c;
		if (r_u8(r, &c)) return DM_EINVAL;
		if (!(c & 0x80)) return DM_OK;
	}
}

static int r_limits(rd* r, uint64_t* min) {
	uint8_t flags;
	if (r_u8(r, &flags) || (flags & ~0x07u)) return DM_EINVAL;
	if (r_uleb(r, min)) return DM_EINVAL;
	if (flags & 1) {
		uint64_t max;
		if (r_uleb(r, &max)) return DM_EINVAL;
	}
	return DM_OK;
}

static int r_name(rd* r, const uint8_t** p, uint32_t* n) {
	uint64_t len;
	if (r_uleb(r, &len) || len > UINT32_MAX || r_bytes(r, len, p)) return DM_EINVAL;
	*n = (uint32_t) len;
	return DM_OK;
}

static int name_is(const uint8_t* p, uint32_t n, const char* s) {
	return n == strlen(s) && !memcmp(p, s, n);
}

static int wasi_module(const uint8_t* p, uint32_t n) {
	return name_is(p, n, "wasi_snapshot_preview1") || name_is(p, n, "wasi_unstable");
}

static int read_types(rd* s, dm_scan* m) {
	uint64_t count;
	if (r_uleb(s, &count) || count > s->n - s->pos) return DM_EINVAL;
	m->nparams = calloc(count ? count : 1, sizeof *m->nparams);
	if (!m->nparams) return DM_ENOMEM;
	m->ntypes = (size_t) count;
	for (uint64_t i = 0; i < count; i++) {
		uint8_t form;
		uint64_t np, nr;
		if (r_u8(s, &form) || form != 0x60) return DM_EINVAL;
		if (r_uleb(s, &np) || np > s->n - s->pos) return DM_EINVAL;
		for (uint64_t k = 0; k < np; k++)
			if (r_valtype(s)) return DM_EINVAL;
		if (r_uleb(s, &nr) || nr > s->n - s->pos) return DM_EINVAL;
		for (uint64_t k = 0; k < nr; k++)
			if (r_valtype(s)) return DM_EINVAL;
		m->nparams[i] = (uint32_t) np;
	}
	return DM_OK;
}

static int push_func(dm_scan* m, uint64_t type) {
	if (type >= m->ntypes) return DM_EINVAL;
	uint32_t* q = realloc(m->ftype, (m->nfunc + 1) * sizeof *q);
	if (!q) return DM_ENOMEM;
	m->ftype = q;
	m->ftype[m->nfunc++] = (uint32_t) type;
	return DM_OK;
}

static int read_imports(rd* s, dm_scan* m) {
	uint64_t count;
	if (r_uleb(s, &count) || count > s->n - s->pos) return DM_EINVAL;
	m->nimports = (size_t) count;
	for (uint64_t i = 0; i < count; i++) {
		const uint8_t *mod, *field;
		uint32_t mn, fn;
		uint8_t kind;
		uint64_t t;
		if (r_name(s, &mod, &mn) || r_name(s, &field, &fn) || r_u8(s, &kind)) return DM_EINVAL;
		if (!wasi_module(mod, mn))
			m->wasi_only = 0;
		else if (kind == 0) {
			if (name_is(field, fn, "random_get"))
				m->env_mask |= DM_ENV_RANDOM;
			else if (name_is(field, fn, "clock_time_get"))
				m->env_mask |= DM_ENV_CLOCK;
			else if (name_is(field, fn, "poll_oneoff"))
				m->env_mask |= DM_ENV_POLL;
		}
		switch (kind) {
			case 0:
				if (r_uleb(s, &t) || push_func(m, t)) return DM_EINVAL;
				break;
			case 1:
				if (r_valtype(s) || r_limits(s, &t)) return DM_EINVAL;
				break;
			case 2:
				if (r_limits(s, &t)) return DM_EINVAL;
				m->has_mem = 1;
				m->mem_min = t;
				break;
			case 3:
				if (r_valtype(s) || r_u8(s, &kind)) return DM_EINVAL;
				break;
			default: return DM_EINVAL;
		}
	}
	return DM_OK;
}

static int read_exports(rd* s, dm_scan* m) {
	uint64_t count;
	if (r_uleb(s, &count) || count > s->n - s->pos) return DM_EINVAL;
	m->exp = calloc(count ? count : 1, sizeof *m->exp);
	if (!m->exp) return DM_ENOMEM;
	m->nexp = (size_t) count;
	for (uint64_t i = 0; i < count; i++) {
		dm_export* e = &m->exp[i];
		uint64_t idx;
		if (r_name(s, &e->name, &e->nlen) || r_u8(s, &e->kind) || r_uleb(s, &idx)) return DM_EINVAL;
		if (idx > UINT32_MAX) return DM_EINVAL;
		e->index = (uint32_t) idx;
	}
	return DM_OK;
}

static int scan_module(const uint8_t* buf, size_t n, dm_scan* m) {
	static const uint8_t magic[8] = {0x00, 'a', 's', 'm', 0x01, 0x00, 0x00, 0x00};
	if (n < 8 || memcmp(buf, magic, 8)) return DM_EINVAL;
	memset(m, 0, sizeof *m);
	m->wasi_only = 1;
	rd top = {buf, n, 8};
	int have_mem_import = 0;
	while (top.pos < n) {
		uint8_t id;
		uint64_t size;
		if (r_u8(&top, &id) || r_uleb(&top, &size) || size > n - top.pos) return DM_EINVAL;
		rd s = {buf + top.pos, (size_t) size, 0};
		top.pos += (size_t) size;
		int rc = DM_OK;
		switch (id) {
			case 1: rc = read_types(&s, m); break;
			case 2:
				rc = read_imports(&s, m);
				have_mem_import = m->has_mem;
				break;
			case 3: {
				uint64_t count;
				if (r_uleb(&s, &count) || count > s.n - s.pos) return DM_EINVAL;
				for (uint64_t i = 0; i < count && !rc; i++) {
					uint64_t t;
					if (r_uleb(&s, &t))
						rc = DM_EINVAL;
					else
						rc = push_func(m, t);
				}
				break;
			}
			case 5: { // memory 0 only; later memories are not used
				uint64_t count, min;
				if (r_uleb(&s, &count) || count > s.n - s.pos) return DM_EINVAL;
				if (count && !have_mem_import) {
					if (r_limits(&s, &min)) return DM_EINVAL;
					m->has_mem = 1;
					m->mem_min = min;
				}
				break;
			}
			case 7: rc = read_exports(&s, m); break;
			default: break;
		}
		if (rc) return rc;
	}
	return DM_OK;
}

static void scan_free(dm_scan* m) {
	free(m->ftype);
	free(m->nparams);
	free(m->exp);
	memset(m, 0, sizeof *m);
}

static long find_export(const dm_scan* m, const char* name, uint8_t kind) {
	for (size_t i = 0; i < m->nexp; i++) {
		const dm_export* e = &m->exp[i];
		if (e->kind == kind && name_is(e->name, e->nlen, name)) return (long) i;
	}
	return -1;
}

static int nullary_func(const dm_scan* m, uint32_t func) {
	return func < m->nfunc && m->nparams[m->ftype[func]] == 0;
}

// run modes in priority order; invoke names the export for modes that use one
static dm_run classify(const dm_scan* m, char* invoke, size_t invlen, char* why, size_t whylen) {
	long i;
	if (m->wasi_only && (i = find_export(m, "_start", 0)) >= 0) {
		if (find_export(m, "memory", 2) >= 0) return RUN_COMMAND;
		snprintf(why, whylen, "command without an exported memory");
		return RUN_NONE;
	}
	if (m->wasi_only && m->nimports > 0 && (i = find_export(m, "_initialize", 0)) >= 0) {
		if (!nullary_func(m, m->exp[i].index)) {
			snprintf(why, whylen, "_initialize takes parameters");
			return RUN_NONE;
		}
		snprintf(invoke, invlen, "_initialize");
		return RUN_REACTOR;
	}
	if (m->nimports > 0) {
		if (m->wasi_only)
			snprintf(why, whylen, "WASI imports but no _start or _initialize");
		else
			snprintf(why, whylen, "imports outside WASI");
		return RUN_NONE;
	}
	if (find_export(m, "memory", 2) < 0) {
		snprintf(why, whylen, "no memory export");
		return RUN_NONE;
	}
	// any other nullary export is usually a getter (tinyimg's tiny_face_box_sizeof), not a workload
	static const char* prefer[] = {"_start", "main", "run", "bench", "benchmark", "_initialize"};
	for (size_t k = 0; k < sizeof prefer / sizeof *prefer; k++) {
		i = find_export(m, prefer[k], 0);
		if (i >= 0 && nullary_func(m, m->exp[i].index)) {
			snprintf(invoke, invlen, "%s", prefer[k]);
			return RUN_INVOKE;
		}
	}
	snprintf(
		why, whylen, "no nullary entry named _start, main, run, bench, benchmark or _initialize"
	);
	return RUN_NONE;
}

// #endregion

// #region inputs

static const char text_src[] =
	"The river bent around the old mill and the stones under the water were smooth from "
	"years of moving current. In the morning the fishermen walked the bank with their nets "
	"over their shoulders and talked about the weather, the price of salt and the new road "
	"that would reach the village before the next harvest. Nobody expected the road to be "
	"finished on time, and nobody was surprised when it was not. ";

static int make_input(const char* name, uint8_t** data, size_t* len, const char** args) {
	*data = NULL;
	*len = 0;
	*args = NULL;
	if (!strcmp(name, "noargs")) return DM_OK;
	if (!strcmp(name, "help")) {
		*args = "--help";
		return DM_OK;
	}
	if (!strcmp(name, "version")) {
		*args = "--version";
		return DM_OK;
	}
	if (!strcmp(name, "stdin-text") || !strcmp(name, "stdin-bin")) {
		*data = malloc(DYN_INPUT_BYTES);
		if (!*data) return DM_ENOMEM;
		*len = DYN_INPUT_BYTES;
		if (!strcmp(name, "stdin-text")) {
			size_t tn = strlen(text_src);
			for (size_t i = 0; i < DYN_INPUT_BYTES; i++) (*data)[i] = (uint8_t) text_src[i % tn];
		}
		else {
			uint32_t x = 1; // xorshift32, seed 1
			for (size_t i = 0; i < DYN_INPUT_BYTES; i += 4) {
				x ^= x << 13;
				x ^= x >> 17;
				x ^= x << 5;
				for (int k = 0; k < 4; k++) (*data)[i + k] = (uint8_t) (x >> (8 * k));
			}
		}
		return DM_OK;
	}
	return DM_EINVAL;
}

static int write_file(const char* path, const uint8_t* b, size_t n) {
	FILE* f = fopen(path, "wb");
	if (!f) return DM_EIO;
	size_t k = n ? fwrite(b, 1, n, f) : 0;
	return fclose(f) == 0 && k == n ? DM_OK : DM_EIO;
}

// #endregion

// #region docker

typedef struct dm_plan {
	const char* name; // container name
	const char* docker;
	const char* image;
	const char* wasmtime; // host path, mounted read-only
	const char* module;   // host path, mounted read-only at /w/module.wasm
	const char* input;    // host path, mounted read-only at /in/input
	const char* out_dir;  // host path, mounted read-write at /out
	uint32_t uid, gid;
	dm_run mode;
	const char* invoke;
	const char* args; // guest arguments for command mode
	int timeout_s;
	uint64_t fuel;         // 0: no fuel limit
	uint64_t mem_limit;    // 0: no memory limit
	const char* coredump;  // file name under out_dir; NULL: no coredump
	const char* cache_dir; // host path mounted read-write at /cache; NULL: no compile cache
	int kill_s;            // docker-level kill after this many seconds; 0: timeout_s + 10
} dm_plan;

static int docker_argv(const dm_plan* p, argv_t* a) {
	int rc = DM_OK;
	const char* head[] = {"run", "--rm", "-i", "--name"};
	if (av_add(a, p->docker)) return DM_ENOMEM;
	for (size_t i = 0; i < sizeof head / sizeof *head && !rc; i++) rc = av_add(a, head[i]);
	if (!rc) rc = av_add(a, p->name);
	const char* flags[] = {"--network",
						   "none",
						   "--read-only",
						   "--tmpfs",
						   "/tmp:size=64m",
						   "--memory",
						   "2g",
						   "--cpus",
						   "1",
						   "--pids-limit",
						   "64",
						   "--security-opt",
						   "no-new-privileges",
						   "--cap-drop",
						   "ALL"};
	for (size_t i = 0; i < sizeof flags / sizeof *flags && !rc; i++) rc = av_add(a, flags[i]);
	if (!rc) rc = av_add(a, "--user");
	if (!rc) rc = av_addf(a, "%u:%u", (unsigned) p->uid, (unsigned) p->gid);
	if (!rc) rc = av_add(a, "-v");
	if (!rc) rc = av_addf(a, "%s:/opt/wasmtime:ro", p->wasmtime);
	if (!rc) rc = av_add(a, "-v");
	if (!rc) rc = av_addf(a, "%s:/w/module.wasm:ro", p->module);
	if (!rc) rc = av_add(a, "-v");
	if (!rc) rc = av_addf(a, "%s:/in/input:ro", p->input);
	if (!rc) rc = av_add(a, "-v");
	if (!rc) rc = av_addf(a, "%s:/out:rw", p->out_dir);
	if (!rc && p->cache_dir) {
		rc = av_add(a, "-v");
		if (!rc) rc = av_addf(a, "%s:/cache:rw", p->cache_dir);
	}
	if (!rc) rc = av_add(a, p->image);
	if (!rc) rc = av_add(a, "/opt/wasmtime");
	if (!rc) rc = av_add(a, "run");
	if (!rc && p->mode != RUN_COMMAND) {
		rc = av_add(a, "--invoke");
		if (!rc) rc = av_add(a, p->invoke);
	}
	// the image home is read-only, so the cache lives on the mount or not at all
	if (!rc) rc = av_add(a, "-C");
	if (!rc) rc = av_add(a, p->cache_dir ? "cache-config=/cache/cache.toml" : "cache=n");
	if (!rc && p->fuel) {
		rc = av_add(a, "-W");
		if (!rc) rc = av_addf(a, "fuel=%llu", (unsigned long long) p->fuel);
	}
	if (!rc && p->mem_limit) {
		rc = av_add(a, "-W");
		if (!rc) rc = av_addf(a, "max-memory-size=%llu", (unsigned long long) p->mem_limit);
	}
	if (!rc) rc = av_add(a, "-W");
	if (!rc) rc = av_addf(a, "timeout=%ds", p->timeout_s);
	if (!rc && p->coredump) {
		rc = av_add(a, "-D");
		if (!rc) rc = av_addf(a, "coredump=/out/%s", p->coredump);
	}
	if (!rc) rc = av_add(a, "/w/module.wasm");
	if (!rc && p->mode == RUN_COMMAND && p->args) rc = av_add(a, p->args);
	return rc;
}

typedef struct dm_proc {
	int code;
	int killed;
	char err[DYN_STDERR_CAP + 1];
	size_t errn;
	uint64_t err_total, out_total; // every byte the container wrote, kept or not
	double wall;
} dm_proc;

// runs docker with stdout captured into buf (stderr dropped); its exit code, -1 when it cannot run
static int docker_capture(char* const argv[], char* buf, size_t cap) {
	int pfd[2];
	if (pipe(pfd)) return -1;
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, pfd[1], 1);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addclose(&fa, pfd[0]);
	pid_t pid;
	int sp = posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	close(pfd[1]);
	if (sp) {
		close(pfd[0]);
		return -1;
	}
	char sink[512];
	size_t n = 0;
	for (;;) {
		int full = n == cap - 1;
		ssize_t r = read(pfd[0], full ? sink : buf + n, full ? sizeof sink : cap - 1 - n);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) break;
		if (!full) n += (size_t) r;
	}
	buf[n] = '\0';
	close(pfd[0]);
	int status = -1;
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// rootless docker maps container uid 0 to the engine's own user; any other uid lands on an
// unprivileged subuid that cannot open the 0660 spool files. -1 when docker info fails
static int docker_is_rootless(const char* docker) {
	char* argv[] = {(char*) docker, "info", "-f", "{{.SecurityOptions}}", NULL};
	char buf[4096];
	if (docker_capture(argv, buf, sizeof buf) != 0) return -1;
	return strstr(buf, "rootless") != NULL;
}

static int docker_rootless(const char* docker) {
	static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
	static int known = -1;
	pthread_mutex_lock(&mu);
	if (known < 0) known = docker_is_rootless(docker);
	int r = known > 0;
	pthread_mutex_unlock(&mu);
	return r;
}

static double now_s(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double) t.tv_sec + (double) t.tv_nsec * 1e-9;
}

static void kill_container(const dm_plan* p) {
	argv_t k = {0};
	pid_t pid;
	posix_spawn_file_actions_t fa;
	if (av_add(&k, p->docker) || av_add(&k, "kill") || av_add(&k, p->name)) {
		av_free(&k);
		return;
	}
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	if (!posix_spawnp(&pid, p->docker, &fa, NULL, k.v, environ)) {
		int st;
		waitpid(pid, &st, 0);
	}
	posix_spawn_file_actions_destroy(&fa);
	av_free(&k);
}

// a restarted daemon left its predecessor's containers compiling and running with nobody to collect
// them (2026-11-28); kills every dyn container whose name carries another pid
int dm_dyn_kill_stale(const char* docker, long own_pid) {
	char* argv[] = {(char*) docker,
					"ps",
					"--format",
					"{{.Names}}",
					"--filter",
					"name=" DM_DYN_NAME_PREFIX,
					NULL};
	char buf[16384], own[64];
	if (docker_capture(argv, buf, sizeof buf) != 0) return -1;
	snprintf(own, sizeof own, "%s%ld-", DM_DYN_NAME_PREFIX, own_pid);
	size_t pl = strlen(DM_DYN_NAME_PREFIX), ol = strlen(own);
	int n = 0;
	for (char *save = NULL, *l = strtok_r(buf, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		if (strncmp(l, DM_DYN_NAME_PREFIX, pl) || !strncmp(l, own, ol)) continue;
		dm_plan p = {.docker = docker, .name = l};
		kill_container(&p);
		n++;
	}
	return n;
}

// runs docker with the input on stdin; stderr is captured up to DYN_STDERR_CAP, stdout is counted
static int run_docker(const dm_plan* p, dm_proc* out, dm_error* err) {
	memset(out, 0, sizeof *out);
	argv_t a = {0};
	int rc = docker_argv(p, &a);
	if (rc) {
		av_free(&a);
		err->code = rc;
		snprintf(err->msg, sizeof err->msg, "argv");
		return rc;
	}
	int in_fd = open(p->input, O_RDONLY | O_CLOEXEC);
	int pfd[2], ofd[2];
	if (in_fd < 0 || pipe(pfd)) {
		if (in_fd >= 0) close(in_fd);
		av_free(&a);
		err->code = DM_EIO;
		snprintf(err->msg, sizeof err->msg, "cannot open input or pipe");
		return DM_EIO;
	}
	if (pipe(ofd)) {
		close(in_fd);
		close(pfd[0]);
		close(pfd[1]);
		av_free(&a);
		err->code = DM_EIO;
		snprintf(err->msg, sizeof err->msg, "cannot open input or pipe");
		return DM_EIO;
	}
	fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
	fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
	fcntl(ofd[0], F_SETFD, FD_CLOEXEC);
	fcntl(ofd[1], F_SETFD, FD_CLOEXEC);
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, in_fd, 0);
	posix_spawn_file_actions_adddup2(&fa, pfd[1], 2);
	posix_spawn_file_actions_adddup2(&fa, ofd[1], 1);
	pid_t pid;
	int spawn = posix_spawnp(&pid, p->docker, &fa, NULL, a.v, environ);
	posix_spawn_file_actions_destroy(&fa);
	close(in_fd);
	close(pfd[1]);
	close(ofd[1]);
	av_free(&a);
	if (spawn) {
		close(pfd[0]);
		close(ofd[0]);
		err->code = DM_ESUB;
		snprintf(err->msg, sizeof err->msg, "cannot spawn docker: %s", strerror(spawn));
		return DM_ESUB;
	}
	double t0 = now_s();
	int kill = kill_after_s > 0 ? kill_after_s : p->kill_s > 0 ? p->kill_s : p->timeout_s + 10;
	double kill_at = t0 + kill;
	int pipe_open = 2, reaped = 0, status = 0;
	struct pollfd pf[2] = {{pfd[0], POLLIN, 0}, {ofd[0], POLLIN, 0}};
	while (!reaped || pipe_open) {
		if (pipe_open) {
			if (poll(pf, 2, 200) > 0) {
				for (int w = 0; w < 2; w++) {
					if (pf[w].fd < 0 || !(pf[w].revents & (POLLIN | POLLHUP | POLLERR))) continue;
					char tmp[4096];
					ssize_t k = read(pf[w].fd, tmp, sizeof tmp);
					if (k <= 0) {
						pf[w].fd = -1;
						pipe_open--;
						continue;
					}
					if (w == 1) {
						out->out_total += (uint64_t) k;
						continue;
					}
					out->err_total += (uint64_t) k;
					for (ssize_t i = 0; i < k && out->errn < DYN_STDERR_CAP; i++)
						out->err[out->errn++] = tmp[i];
				}
			}
		}
		else {
			struct timespec ts = {0, 50000000};
			nanosleep(&ts, NULL);
		}
		if (!reaped && waitpid(pid, &status, WNOHANG) == pid) reaped = 1;
		if (!reaped && !out->killed && now_s() >= kill_at) {
			kill_container(p);
			out->killed = 1;
		}
	}
	close(pfd[0]);
	close(ofd[0]);
	out->err[out->errn] = '\0';
	out->code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
	out->wall = now_s() - t0;
	return DM_OK;
}

// #endregion

// #region outcomes and results

typedef enum dm_outcome
{
	OUT_CLEAN,
	OUT_FUEL,
	OUT_GROW,
	OUT_TIMEOUT,
	OUT_TRAP,
	OUT_DOCKER
} dm_outcome;

static dm_outcome outcome(const dm_proc* p, int* exit_status) {
	if (p->killed || strstr(p->err, "wasm trap: interrupt")) return OUT_TIMEOUT;
	if (strstr(p->err, "all fuel consumed")) return OUT_FUEL;
	if (strstr(p->err, "forcing trap when growing memory")) return OUT_GROW;
	if (p->code == 125 || p->code == 126 || p->code == 127 ||
		strstr(p->err, "failed to open wasm module"))
		return OUT_DOCKER;
	if (strstr(p->err, "Error:") || strstr(p->err, "wasm trap")) return OUT_TRAP;
	*exit_status = p->code;
	return OUT_CLEAN;
}

static const char* outcome_name(dm_outcome o) {
	switch (o) {
		case OUT_CLEAN: return "clean exit";
		case OUT_FUEL: return "fuel exhausted without coredump";
		case OUT_GROW: return "grow trap";
		case OUT_TIMEOUT: return "timeout";
		case OUT_TRAP: return "other trap";
		case OUT_DOCKER: return "docker or wasmtime setup error";
	}
	return "unknown";
}

// the line of wasmtime's stderr that says why: the last "wasm trap: ...", else the deepest "Caused
// by" entry (numbered or not), else the first "Error: ..." line; at most n - 1 bytes
void dm_dyn_trap_reason(const char* err, char* out, size_t n) {
	if (!n) return;
	out[0] = 0;
	if (!err) return;
	const char* hit = NULL;
	for (const char* p = err; (p = strstr(p, "wasm trap: ")); p++) hit = p;
	if (!hit) {
		const char* p = strstr(err, "Caused by:");
		p = p ? strchr(p, '\n') : NULL;
		while (p && !strncmp(p, "\n    ", 5) && p[5] != ' ') {
			const char* q = p + 5;
			hit = q;
			p = strchr(q, '\n');
		}
	}
	int lines = 1;
	if (!hit && (hit = strstr(err, "Error: "))) lines = 2;
	if (!hit) return;
	// a bare error line keeps the next non-blank line: four profile runs said only "failed to parse
	// WebAssembly module" (2026-11-27)
	size_t k = 0;
	for (const char* p = hit; *p && k + 1 < n; p++) {
		if (*p == '\n') {
			if (--lines == 0) break;
			while (p[1] == '\n' || p[1] == ' ') p++;
			if (!p[1]) break;
			if (k + 4 >= n) break;
			memcpy(out + k, " | ", 3);
			k += 3;
			continue;
		}
		out[k++] = *p >= 32 && *p < 127 ? *p : '?';
	}
	out[k] = 0;
}

static void note_add(dm_dyn_result* r, const char* fmt, ...) {
	size_t used = strlen(r->note);
	if (used) snprintf(r->note + used, sizeof r->note - used, "; ");
	used = strlen(r->note);
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(r->note + used, sizeof r->note - used, fmt, ap);
	va_end(ap);
}

static long snap_add(
	dm_dyn_result* r, const char* path, const char* label, int ladder, uint64_t fuel,
	uint64_t mem_limit, int parent
) {
	dm_snap_info* q = realloc(r->snaps, (r->nsnaps + 1) * sizeof *q);
	if (!q) return -1;
	r->snaps = q;
	dm_snap_info* s = &q[r->nsnaps];
	memset(s, 0, sizeof *s);
	snprintf(s->path, sizeof s->path, "%s/%s", path, label);
	s->ladder = ladder;
	s->fuel = fuel;
	s->mem_limit = mem_limit;
	s->parent = parent;
	return (long) r->nsnaps++;
}

static int file_exists(const char* p) {
	return access(p, F_OK) == 0;
}

// pages that differ over the range both memories cover; a size mismatch is reported apart, since
// counting every page as different hid whether replays differed in content or only in length
static uint32_t differing_pages(const dm_mem* a, const dm_mem* b, int* size_differs) {
	static uint8_t zero[DM_PAGE];
	uint32_t n = a->npages < b->npages ? a->npages : b->npages;
	*size_differs = a->size != b->size;
	uint32_t diff = 0;
	for (uint32_t pg = 0; pg < n; pg++) {
		const uint8_t *pa = dm_mem_page(a, pg), *pb = dm_mem_page(b, pg);
		if (!pa) pa = zero;
		if (!pb) pb = zero;
		if (memcmp(pa, pb, DM_PAGE)) diff++;
	}
	return diff;
}

// #endregion

// #region run

static int fail_run(dm_error* err, int code, const char* msg) {
	err->code = code;
	snprintf(err->msg, sizeof err->msg, "%s", msg);
	return code;
}

// docker -v arguments split on ':' and ','
static int path_ok(const char* p) {
	return p && p[0] == '/' && !strchr(p, ':') && !strchr(p, ',');
}

int dm_dyn_run_obs(
	const dm_dyn_cfg* cfg, const char* wasm_path, const char* input_name, dm_dyn_result* res,
	dm_dyn_obs* obs, dm_error* err
) {
	memset(res, 0, sizeof *res);
	dm_dyn_obs scratch;
	if (!obs) obs = &scratch;
	memset(obs, 0, sizeof *obs);
	snprintf(res->input, sizeof res->input, "%s", input_name);
	if (cfg->fuel_lo_log2 < 0 || cfg->fuel_hi_log2 > 63 || cfg->fuel_lo_log2 > cfg->fuel_hi_log2)
		return fail_run(err, DM_EINVAL, "fuel ladder bounds");
	if (cfg->timeout_s <= 0 || cfg->growth_steps < 0 || cfg->growth_steps > 40)
		return fail_run(err, DM_EINVAL, "timeout or growth steps");
	char* module = realpath(wasm_path, NULL);
	char* out_dir = realpath(cfg->out_dir, NULL);
	int rc = DM_EINVAL;
	uint8_t *data = NULL, *mod = NULL;
	dm_scan scan = {0};
	if (!module || !out_dir || !path_ok(module) || !path_ok(out_dir) || !path_ok(cfg->wasmtime)) {
		rc = fail_run(err, DM_EREFUSE, "paths must be absolute with no ':' or ','");
		goto done;
	}
	FILE* f = fopen(module, "rb");
	size_t mn = 0;
	if (!f) {
		rc = fail_run(err, DM_EIO, "cannot open module");
		goto done;
	}
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz < 0 || (unsigned long long) sz > DYN_MAX_MODULE) {
		fclose(f);
		rc = fail_run(err, DM_ELIMIT, "module too large or unreadable");
		goto done;
	}
	mod = malloc((size_t) sz + 1);
	mn = mod ? fread(mod, 1, (size_t) sz, f) : 0;
	fclose(f);
	if (!mod || mn != (size_t) sz) {
		rc = fail_run(err, DM_EIO, "cannot read module");
		goto done;
	}
	if (scan_module(mod, mn, &scan)) {
		rc = fail_run(err, DM_EINVAL, "module does not parse");
		goto done;
	}
	char why[128] = "", invoke[128] = "";
	obs->env_mask = scan.env_mask;
	dm_run mode = classify(&scan, invoke, sizeof invoke, why, sizeof why);
	if (mode == RUN_NONE) {
		rc = fail_run(err, DM_ENOTSUP, why);
		goto done;
	}
	const char* args = NULL;
	size_t dn = 0;
	rc = make_input(input_name, &data, &dn, &args);
	if (rc) {
		rc = fail_run(err, rc, "unknown input");
		goto done;
	}
	char input_path[PATH_MAX];
	snprintf(input_path, sizeof input_path, "%s/input-%s.bin", out_dir, input_name);
	rc = write_file(input_path, data, dn);
	if (rc) {
		rc = fail_run(err, rc, "cannot write input");
		goto done;
	}
	res->ingress_bytes = (uint32_t) (dn + (args ? strlen(args) : 0));
	res->determinism = -1;
	double t0 = now_s();
	char name[128];
	dm_plan plan = {
		.docker = "docker",
		.image = "ubuntu:24.04",
		.wasmtime = cfg->wasmtime,
		.module = module,
		.input = input_path,
		.out_dir = out_dir,
		.mode = mode,
		.invoke = invoke,
		.args = args,
		.timeout_s = cfg->timeout_s,
		.uid = (uint32_t) getuid(),
		.gid = (uint32_t) getgid()
	};
	if (docker_rootless(cfg->docker ? cfg->docker : plan.docker)) plan.uid = plan.gid = 0;
	if (cfg->docker) plan.docker = cfg->docker;
	if (cfg->image) plan.image = cfg->image;
	int last_fuel_snap = -1;
	uint64_t last_trapped = 0;
	char label[64], host[PATH_MAX];
	dm_proc pr;
	int st = 0, ran = 0;

	// every invocation compiled the module again inside the 40 s kill: 30 s per step for a 40 MB
	// module, and 100 MB ones were killed before they ran (2026-11-28). One compile at fuel 1 under
	// its own limit fills the cache; fuel, timeout and memory limits do not change its key
	if (cfg->cache_dir) {
		char toml[PATH_MAX];
		snprintf(toml, sizeof toml, "%s/cache.toml", cfg->cache_dir);
		static const char conf[] = "[cache]\ndirectory = \"/cache/c\"\n";
		if (!path_ok(cfg->cache_dir) || write_file(toml, (const uint8_t*) conf, sizeof conf - 1)) {
			rc = fail_run(err, DM_EIO, "cannot write the compile cache config");
			goto done;
		}
		plan.cache_dir = cfg->cache_dir;
		snprintf(name, sizeof name, "%s%ld-%lu", DM_DYN_NAME_PREFIX, (long) getpid(), next_seq());
		plan.name = name;
		plan.fuel = 1;
		plan.mem_limit = cfg->max_memory;
		plan.coredump = NULL;
		plan.kill_s = cfg->compile_s > 0 ? cfg->compile_s : 600;
		if ((rc = run_docker(&plan, &pr, err))) goto done;
		if (pr.killed) {
			char m[96];
			snprintf(m, sizeof m, "compiling the module took over %d s", plan.kill_s);
			rc = fail_run(err, DM_ELIMIT, m);
			goto done;
		}
		plan.kill_s = 0;
	}

	// fuel ladder: stop at the first budget that exits without a trap
	for (int lg = cfg->fuel_lo_log2; lg <= cfg->fuel_hi_log2; lg++) {
		snprintf(label, sizeof label, "fuel-%02d.coredump", lg);
		snprintf(name, sizeof name, "%s%ld-%lu", DM_DYN_NAME_PREFIX, (long) getpid(), next_seq());
		plan.name = name;
		plan.fuel = 1ull << lg;
		plan.mem_limit = cfg->max_memory;
		plan.coredump = label;
		if (run_docker(&plan, &pr, err)) {
			note_add(res, "docker run failed at fuel 2^%d", lg);
			break;
		}
		ran = 1;
		obs->stdout_bytes = pr.out_total;
		obs->stderr_bytes = pr.err_total;
		obs->fuel_hi = plan.fuel;
		dm_outcome oc = outcome(&pr, &st);
		if (oc == OUT_DOCKER) {
			// the engine's fault, not the guest's: fail the job so it shows up in status
			rc = err->code = DM_ESUB;
			snprintf(
				err->msg, sizeof err->msg, "setup failed at fuel 2^%d (exit %d): %s", lg, pr.code,
				pr.err
			);
			for (char* c = err->msg; *c; c++)
				if (*c == '\n') *c = ' ';
			goto done;
		}
		snprintf(host, sizeof host, "%s/%s", out_dir, label);
		if (oc == OUT_FUEL && file_exists(host)) {
			last_fuel_snap = (int) snap_add(res, out_dir, label, 0, plan.fuel, 0, last_fuel_snap);
			last_trapped = plan.fuel;
			continue;
		}
		if (oc == OUT_CLEAN) {
			res->exited = 1;
			res->exit_status = st;
			note_add(res, "exited at fuel 2^%d", lg);
		}
		else {
			// a guest that traps on its own (abort, oom) still leaves its final heap
			if (oc == OUT_TRAP && file_exists(host))
				last_fuel_snap =
					(int) snap_add(res, out_dir, label, 0, plan.fuel, 0, last_fuel_snap);
			char why[240] = "";
			if (oc == OUT_TRAP) dm_dyn_trap_reason(pr.err, why, sizeof why);
			note_add(
				res, "fuel 2^%d: %s%s%s%s", lg, outcome_name(oc), why[0] ? " (" : "", why,
				why[0] ? ")" : ""
			);
		}
		break;
	}
	res->last_trapped_fuel = last_trapped;
	obs->fuel_lo = last_trapped;
	if (!ran) obs->fuel_hi = 0;

	// growth ladder: memory limits at initial x 2^j, fuel fixed at the last trapped budget
	uint64_t init = scan.has_mem ? scan.mem_min * 65536ull : 0;
	if (init && cfg->growth_steps > 0) {
		uint64_t fuel = last_trapped ? last_trapped : 1ull << cfg->fuel_hi_log2;
		int grow_no_core = 0;
		for (int j = 0; j < cfg->growth_steps; j++) {
			uint64_t M = init << j;
			if (M > cfg->max_memory) break;
			snprintf(label, sizeof label, "grow-%02d.coredump", j);
			snprintf(
				name, sizeof name, "%s%ld-%lu", DM_DYN_NAME_PREFIX, (long) getpid(), next_seq()
			);
			plan.name = name;
			plan.fuel = fuel;
			plan.mem_limit = M;
			plan.coredump = label;
			if (run_docker(&plan, &pr, err)) {
				note_add(res, "docker run failed at %llu bytes", (unsigned long long) M);
				break;
			}
			// wasmtime 51 writes no coredump for trap-on-grow-failure, so the limit makes
			// memory.grow return -1 and the guest's own oom abort (unreachable) dumps instead
			dm_outcome oc = outcome(&pr, &st);
			if (oc != OUT_TRAP && oc != OUT_GROW) {
				note_add(
					res, "growth stopped at %llu bytes: %s", (unsigned long long) M,
					outcome_name(oc)
				);
				break;
			}
			snprintf(host, sizeof host, "%s/%s", out_dir, label);
			if (!file_exists(host)) {
				grow_no_core++;
				continue;
			}
			dm_mem gm = {0};
			dm_error ge = {0};
			int grew = !dm_coredump_load(host, &gm, &ge) && gm.size > (M >> 1);
			dm_mem_free(&gm);
			if (grew)
				snap_add(res, out_dir, label, 1, fuel, M, -1);
			else
				grow_no_core++;
		}
		if (grow_no_core) note_add(res, "%d growth rungs gave no usable coredump", grow_no_core);
	}

	// determinism: replay the largest trapped budget and compare pages
	if (last_fuel_snap >= 0) {
		snprintf(label, sizeof label, "replay.coredump");
		snprintf(name, sizeof name, "%s%ld-%lu", DM_DYN_NAME_PREFIX, (long) getpid(), next_seq());
		plan.name = name;
		plan.fuel = last_trapped;
		plan.mem_limit = cfg->max_memory;
		plan.coredump = label;
		if (run_docker(&plan, &pr, err)) {
			note_add(res, "docker run failed on replay");
		}
		else {
			snprintf(host, sizeof host, "%s/%s", out_dir, label);
			dm_outcome oc = outcome(&pr, &st);
			dm_mem a, b;
			if (oc == OUT_FUEL && file_exists(host) &&
				!dm_coredump_load(res->snaps[last_fuel_snap].path, &a, err)) {
				if (!dm_coredump_load(host, &b, err)) {
					int size_differs = 0;
					uint32_t diff = differing_pages(&a, &b, &size_differs);
					res->determinism = diff == 0 && !size_differs;
					res->det_pages_differ = diff;
					if (size_differs)
						note_add(
							res, "replay memory is %u pages, the snapshot %u", b.npages, a.npages
						);
					snap_add(res, out_dir, label, 2, last_trapped, 0, last_fuel_snap);
					dm_mem_free(&b);
				}
				else {
					note_add(res, "replay coredump unreadable");
				}
				dm_mem_free(&a);
			}
			else {
				note_add(res, "replay: %s", outcome_name(oc));
			}
		}
	}
	res->wall_s = now_s() - t0;
	rc = DM_OK;

done:
	free(data);
	free(mod);
	free(module);
	free(out_dir);
	scan_free(&scan);
	return rc;
}

int dm_dyn_run(
	const dm_dyn_cfg* cfg, const char* wasm_path, const char* input_name, dm_dyn_result* res,
	dm_error* err
) {
	return dm_dyn_run_obs(cfg, wasm_path, input_name, res, NULL, err);
}

void dm_dyn_result_free(dm_dyn_result* r) {
	free(r->snaps);
	memset(r, 0, sizeof *r);
}

// #endregion

// #region json

static int json_str(dm_buf* b, const char* s) {
	int rc = dm_buf_put(b, "\"", 1);
	for (const unsigned char* p = (const unsigned char*) s; !rc && *p; p++) {
		if (*p == '"' || *p == '\\')
			rc = dm_buf_printf(b, "\\%c", *p);
		else if (*p < 0x20)
			rc = dm_buf_printf(b, "\\u%04x", *p);
		else
			rc = dm_buf_put(b, p, 1);
	}
	return rc ? rc : dm_buf_put(b, "\"", 1);
}

int dm_dyn_result_to_json(const dm_dyn_result* r, dm_buf* out) {
	int rc = dm_buf_printf(out, "{\"input\":");
	if (!rc) rc = json_str(out, r->input);
	if (!rc)
		rc = dm_buf_printf(
			out,
			",\"ingress_bytes\":%u,\"exited\":%s,\"exit_status\":%d,"
			"\"last_trapped_fuel\":%llu,\"determinism\":%d,\"det_pages_differ\":%u,"
			"\"wall_s\":%.3f,\"note\":",
			r->ingress_bytes, r->exited ? "true" : "false", r->exit_status,
			(unsigned long long) r->last_trapped_fuel, r->determinism, r->det_pages_differ,
			r->wall_s
		);
	if (!rc) rc = json_str(out, r->note);
	if (!rc) rc = dm_buf_printf(out, ",\"snaps\":[");
	for (size_t i = 0; !rc && i < r->nsnaps; i++) {
		const dm_snap_info* s = &r->snaps[i];
		const char* base = strrchr(s->path, '/');
		rc = dm_buf_printf(out, "%s{\"path\":", i ? "," : "");
		if (!rc) rc = json_str(out, base ? base + 1 : s->path);
		if (!rc)
			rc = dm_buf_printf(
				out,
				",\"ladder\":%d,\"fuel\":%llu,\"mem_limit\":%llu,"
				"\"parent\":%d}",
				s->ladder, (unsigned long long) s->fuel, (unsigned long long) s->mem_limit,
				s->parent
			);
	}
	return rc ? rc : dm_buf_printf(out, "]}");
}

int dm_dyn_obs_json(const dm_dyn_obs* o, dm_buf* out) {
	return dm_buf_printf(
		out,
		"\"stdout_bytes\":%llu,\"stderr_bytes\":%llu,\"fuel_lo\":%llu,"
		"\"fuel_hi\":%llu,\"env_mask\":%u",
		(unsigned long long) o->stdout_bytes, (unsigned long long) o->stderr_bytes,
		(unsigned long long) o->fuel_lo, (unsigned long long) o->fuel_hi, o->env_mask
	);
}

// #endregion

// #region quality

uint32_t dm_dyn_pages_changed(const dm_mem* snap, const dm_mem* img) {
	static uint8_t zero[DM_PAGE];
	uint32_t n = snap->npages > img->npages ? snap->npages : img->npages;
	uint32_t diff = 0;
	for (uint32_t pg = 0; pg < n; pg++) {
		const uint8_t* pa = pg < snap->npages ? dm_mem_page(snap, pg) : NULL;
		const uint8_t* pb = pg < img->npages ? dm_mem_page(img, pg) : NULL;
		if (pa == pb) continue;
		if (memcmp(pa ? pa : zero, pb ? pb : zero, DM_PAGE)) diff++;
	}
	return diff;
}

int dm_q_level(const dm_qcfg* c, int nsnaps, uint64_t fuel_lo, int64_t pages_changed) {
	if (nsnaps <= 0) return 1;
	if (pages_changed >= 0 && fuel_lo >= c->q3_fuel && pages_changed >= (int64_t) c->q3_pages)
		return 3;
	return 2;
}

int dm_q_startup(const dm_qcfg* c, int exited, uint64_t fuel_hi, int64_t pages_changed) {
	return (exited && fuel_hi < c->q2_fuel) ||
		   (pages_changed >= 0 && pages_changed < (int64_t) c->q2_pages);
}

// #endregion
