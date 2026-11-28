#define _XOPEN_SOURCE 700

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "engine.h"

#define CODEGEN_TIMEOUT_S 60
#define CODEGEN_OUT_CAP 65536

// #region probe

static double now_s(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double) t.tv_sec + (double) t.tv_nsec * 1e-9;
}

// lazy: defaults; liftoff: baseline only; turbofan: optimizing only, compiled eagerly
static int mode_flags(const char* mode, const char** flags) {
	if (!strcmp(mode, "lazy")) return 0;
	if (!strcmp(mode, "liftoff")) {
		flags[0] = "--liftoff";
		flags[1] = "--no-wasm-tier-up";
		flags[2] = "--no-wasm-lazy-compilation";
		return 3;
	}
	if (!strcmp(mode, "turbofan")) {
		flags[0] = "--no-liftoff";
		flags[1] = "--no-wasm-lazy-compilation";
		return 2;
	}
	return -1;
}

// runs node on the probe script; keeps stdout (one JSON line), drops stderr, caps address space
int dm_codegen_probe(
	const char* node, const char* script, const char* wasm, const char* mode, uint64_t as_bytes,
	dm_buf* out, dm_error* err
) {
	const char* flags[3];
	int nf = mode_flags(mode, flags);
	if (nf < 0) {
		err->code = DM_EINVAL;
		snprintf(err->msg, sizeof err->msg, "unknown mode");
		return DM_EINVAL;
	}
	char* argv[12];
	int k = 0;
	argv[k++] = (char*) node;
	argv[k++] = "--expose-gc";
	for (int i = 0; i < nf; i++) argv[k++] = (char*) flags[i];
	argv[k++] = (char*) script;
	argv[k++] = (char*) wasm;
	argv[k] = NULL;

	int pfd[2];
	if (pipe(pfd)) {
		err->code = DM_EIO;
		snprintf(err->msg, sizeof err->msg, "pipe");
		return DM_EIO;
	}
	double t0 = now_s();
	pid_t pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		err->code = DM_ESUB;
		snprintf(err->msg, sizeof err->msg, "fork");
		return DM_ESUB;
	}
	if (pid == 0) {
		if (as_bytes) {
			struct rlimit rl = {as_bytes, as_bytes};
			if (setrlimit(RLIMIT_AS, &rl)) _exit(126);
		}
		dup2(pfd[1], 1);
		int dn = open("/dev/null", O_WRONLY);
		if (dn >= 0) dup2(dn, 2);
		close(pfd[0]);
		close(pfd[1]);
		execv(node, argv);
		_exit(127);
	}
	close(pfd[1]);
	char buf[CODEGEN_OUT_CAP];
	size_t got = 0;
	int open_pipe = 1, timed_out = 0, status = 0, reaped = 0;
	while (!reaped) {
		if (open_pipe) {
			struct pollfd pf = {pfd[0], POLLIN, 0};
			if (poll(&pf, 1, 200) > 0) {
				char tmp[4096];
				ssize_t r = read(pfd[0], tmp, sizeof tmp);
				if (r <= 0) open_pipe = 0;
				for (ssize_t i = 0; i < r && got < sizeof buf; i++) buf[got++] = tmp[i];
			}
		}
		if (!reaped && waitpid(pid, &status, WNOHANG) == pid) reaped = 1;
		if (!reaped && !timed_out && now_s() - t0 > CODEGEN_TIMEOUT_S) {
			kill(pid, SIGKILL);
			timed_out = 1;
		}
	}
	close(pfd[0]);
	while (got && (buf[got - 1] == '\n' || buf[got - 1] == '\r')) got--;
	int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
	int rc = dm_buf_printf(
		out,
		"{\"mode\":\"%s\",\"wall_s\":%.3f,\"exit\":%d,\"timed_out\":%s,"
		"\"address_space_bytes\":%llu,\"probe\":",
		mode, now_s() - t0, exit_code, timed_out ? "true" : "false", (unsigned long long) as_bytes
	);
	if (!rc) rc = dm_buf_put(out, got ? buf : "null", got ? got : 4);
	if (!rc) rc = dm_buf_put(out, "}", 1);
	return rc;
}

// #endregion

// #region cli

#ifdef DM_CODEGEN_CLI
int main(int argc, char** argv) {
	if (argc != 6) {
		fprintf(
			stderr,
			"usage: %s <node> <codegen.ts> <file.wasm> <lazy|liftoff|turbofan> "
			"<address-space bytes, 0 for none>\n",
			argv[0]
		);
		return 2;
	}
	dm_buf out = {0};
	dm_error err = {0};
	int rc = dm_codegen_probe(
		argv[1], argv[2], argv[3], argv[4], strtoull(argv[5], NULL, 10), &out, &err
	);
	if (rc) {
		fprintf(stderr, "codegen: %s\n", err.msg);
		return 1;
	}
	fwrite(out.p, 1, out.n, stdout);
	fputc('\n', stdout);
	dm_buf_free(&out);
	return 0;
}
#endif

// #endregion
