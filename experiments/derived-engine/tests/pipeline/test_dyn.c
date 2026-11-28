// dyn: scanner, argv, inputs and JSON always run; docker ladders run when DM_SLOW=1 and
// DM_WASMTIME names the wasmtime binary (absolute path). Run from engine/.

#include "../../src/pipeline/dyn.c"

#include <stdio.h>

static int checks;

static void check(int ok, const char* what) {
	checks++;
	if (!ok) {
		fprintf(stderr, "FAIL: %s\n", what);
		exit(1);
	}
}

static char* slurp(const char* path, size_t* n) {
	FILE* f = fopen(path, "rb");
	check(f != NULL, path);
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	char* b = malloc((size_t) sz + 1);
	check(fread(b, 1, (size_t) sz, f) == (size_t) sz, "read fixture");
	fclose(f);
	*n = (size_t) sz;
	return b;
}

static dm_run kind_of(const char* fixture, char* invoke, size_t invlen, char* why) {
	size_t n;
	uint8_t* b = (uint8_t*) slurp(fixture, &n);
	dm_scan s;
	check(scan_module(b, n, &s) == DM_OK, "scan parses fixture");
	dm_run k = classify(&s, invoke, invlen, why, 128);
	scan_free(&s);
	free(b);
	return k;
}

static void test_classify(void) {
	char inv[128], why[128];
	const char* w = "tests/fixtures/wat-dyn/";
	char p[256];
	snprintf(p, sizeof p, "%s%s", w, "work.wasm");
	check(kind_of(p, inv, sizeof inv, why) == RUN_COMMAND, "work is a command");
	snprintf(p, sizeof p, "%s%s", w, "args.wasm");
	check(kind_of(p, inv, sizeof inv, why) == RUN_COMMAND, "args is a command");
	snprintf(p, sizeof p, "%s%s", w, "nullary.wasm");
	check(
		kind_of(p, inv, sizeof inv, why) == RUN_NONE,
		"a nullary export not named as an entry is not invoked"
	);
	snprintf(p, sizeof p, "%s%s", w, "reactor.wasm");
	check(
		kind_of(p, inv, sizeof inv, why) == RUN_INVOKE && !strcmp(inv, "_initialize"),
		"reactor without imports invokes _initialize"
	);
	snprintf(p, sizeof p, "%s%s", w, "imports-env.wasm");
	check(kind_of(p, inv, sizeof inv, why) == RUN_NONE, "non-WASI import is not runnable");
	check(!strcmp(why, "imports outside WASI"), "reason for non-WASI import");
	snprintf(p, sizeof p, "%s", "tests/fixtures/tinyimg.wasm");
	memset(why, 0, sizeof why);
	dm_run tk = kind_of(p, inv, sizeof inv, why);
	printf("tinyimg: class=%d invoke=%s why=%s\n", (int) tk, inv, why);
}

static void test_scan_refuses_garbage(void) {
	uint8_t junk[12] = {0, 'a', 's', 'm', 2, 0, 0, 0, 1, 0x80, 0x80, 0x80};
	dm_scan s;
	check(scan_module(junk, sizeof junk, &s) == DM_EINVAL, "bad version refused");
	uint8_t trunc[] = {0, 'a', 's', 'm', 1, 0, 0, 0, 1, 0x40};
	check(scan_module(trunc, sizeof trunc, &s) == DM_EINVAL, "section past end refused");
}

static void test_inputs(void) {
	uint8_t *a, *b;
	size_t na, nb;
	const char* args;
	check(make_input("stdin-text", &a, &na, &args) == DM_OK && na == 4096, "text is 4 KiB");
	check(make_input("stdin-text", &b, &nb, &args) == DM_OK && !memcmp(a, b, na), "text fixed");
	free(a);
	free(b);
	check(make_input("stdin-bin", &a, &na, &args) == DM_OK && na == 4096, "prng is 4 KiB");
	check(make_input("stdin-bin", &b, &nb, &args) == DM_OK && !memcmp(a, b, na), "prng fixed");
	free(a);
	free(b);
	check(
		make_input("help", &a, &na, &args) == DM_OK && na == 0 && !strcmp(args, "--help"),
		"help is an argument"
	);
	check(make_input("noargs", &a, &na, &args) == DM_OK && na == 0 && args == NULL, "noargs");
	check(make_input("nope", &a, &na, &args) == DM_EINVAL, "unknown input refused");
}

static void test_argv(void) {
	dm_plan p = {
		.name = "derived-test-argv-1",
		.docker = "docker",
		.image = "ubuntu:24.04",
		.wasmtime = "/opt/wt/wasmtime",
		.module = "/w/m.wasm",
		.input = "/o/in.bin",
		.out_dir = "/o",
		.uid = 1001,
		.gid = 1002,
		.mode = RUN_COMMAND,
		.args = "--help",
		.timeout_s = 30,
		.fuel = 1048576,
		.mem_limit = 0,
		.coredump = "fuel-20.coredump"
	};
	argv_t a = {0};
	check(docker_argv(&p, &a) == DM_OK, "argv builds");
	char line[4096] = "";
	for (size_t i = 0; i < a.n; i++) {
		strcat(line, a.v[i]);
		strcat(line, " ");
	}
	const char* want[] = {
		"--network none",
		"--read-only",
		"--tmpfs /tmp:size=64m",
		"--memory 2g",
		"--cpus 1",
		"--pids-limit 64",
		"--user 1001:1002",
		"--security-opt no-new-privileges",
		"--cap-drop ALL",
		"/opt/wt/wasmtime:/opt/wasmtime:ro",
		"/w/m.wasm:/w/module.wasm:ro",
		"/o/in.bin:/in/input:ro",
		"/o:/out:rw",
		"ubuntu:24.04 /opt/wasmtime run -C cache=n -W fuel=1048576 -W timeout=30s",
		"-D coredump=/out/fuel-20.coredump /w/module.wasm --help"
	};
	for (size_t i = 0; i < sizeof want / sizeof *want; i++)
		check(strstr(line, want[i]) != NULL, want[i]);
	check(strstr(line, "--invoke") == NULL, "no invoke in command mode");
	check(strstr(line, "sh -c") == NULL && strstr(line, "/bin/sh") == NULL, "no shell");
	av_free(&a);

	p.mode = RUN_INVOKE;
	p.invoke = "tiny_init";
	p.args = NULL;
	p.fuel = 0;
	p.mem_limit = 4096;
	check(docker_argv(&p, &a) == DM_OK, "invoke argv builds");
	memset(line, 0, sizeof line);
	for (size_t i = 0; i < a.n; i++) {
		strcat(line, a.v[i]);
		strcat(line, " ");
	}
	check(strstr(line, "run --invoke tiny_init -C cache=n") != NULL, "invoke after run");
	check(strstr(line, "--invoke") < strstr(line, " /w/module.wasm "), "invoke before module");
	check(
		strstr(line, "-W max-memory-size=4096 ") != NULL && !strstr(line, "trap-on-grow"),
		"growth flags: a memory limit and no trap-on-grow-failure"
	);
	av_free(&a);

	p.cache_dir = "/c";
	check(docker_argv(&p, &a) == DM_OK, "cache argv builds");
	memset(line, 0, sizeof line);
	for (size_t i = 0; i < a.n; i++) {
		strcat(line, a.v[i]);
		strcat(line, " ");
	}
	check(strstr(line, "-v /c:/cache:rw ") != NULL, "cache dir mounted read-write");
	check(
		strstr(line, "-C cache-config=/cache/cache.toml ") != NULL && !strstr(line, "cache=n"),
		"cache config instead of cache=n"
	);
	av_free(&a);
}

static void fake_docker(const char* path, const char* body);

// with a cache, the first compile runs at fuel 1 under compile_s; one over it fails the run as a
// limit
static void test_compile_limit(void) {
	char dir[128], docker[160], cache[160], toml[200], wp[] = "tests/fixtures/wat-dyn/work.wasm";
	snprintf(dir, sizeof dir, "/tmp/dm-dyn-compile-%ld", (long) getpid());
	mkdir(dir, 0700);
	snprintf(docker, sizeof docker, "%s/docker", dir);
	snprintf(cache, sizeof cache, "%s/cache", dir);
	mkdir(cache, 0700);
	fake_docker(
		docker, "case $1 in info) echo '[name=seccomp]' ;; kill) ;;\n"
				"*) echo \"$@\" > \"$(dirname \"$0\")/args\"; sleep 2 ;; esac"
	);
	dm_dyn_cfg c = {
		.wasmtime = "/bin/true",
		.docker = docker,
		.image = "ubuntu:24.04",
		.out_dir = dir,
		.timeout_s = 30,
		.max_memory = 1ull << 30,
		.fuel_lo_log2 = 20,
		.fuel_hi_log2 = 22,
		.cache_dir = cache,
		.compile_s = 1
	};
	dm_dyn_result r;
	dm_error e = {0};
	check(
		dm_dyn_run_obs(&c, wp, "noargs", &r, NULL, &e) == DM_ELIMIT,
		"compile over the limit is a limit"
	);
	check(strstr(e.msg, "compiling the module took over 1 s") != NULL, "the limit is named");
	check(r.nsnaps == 0, "no fuel run after a failed compile");
	snprintf(toml, sizeof toml, "%s/cache.toml", cache);
	check(access(toml, F_OK) == 0, "cache config written");
	char args[200];
	snprintf(args, sizeof args, "%s/args", dir);
	FILE* f = fopen(args, "r");
	char line[2048] = "";
	if (f) {
		if (!fgets(line, sizeof line, f)) line[0] = 0;
		fclose(f);
	}
	check(
		strstr(line, "-W fuel=1 ") != NULL &&
			strstr(line, "cache-config=/cache/cache.toml") != NULL,
		"the warm compile runs at fuel 1 against the cache"
	);
	dm_dyn_result_free(&r);
}

// the first live run filed every run as a guest trap: wasmtime could not open the 0660 module
// as the remapped container uid, and the 100-byte error matched "Error:"
static void test_outcome(void) {
	dm_proc p = {.code = 1};
	int st = -1;
	snprintf(
		p.err, sizeof p.err,
		"Error: failed to open wasm module \"/w/module.wasm\"\n\n"
		"Caused by:\n    Permission denied (os error 13)\n"
	);
	check(outcome(&p, &st) == OUT_DOCKER, "unreadable module is a setup error");
	snprintf(
		p.err, sizeof p.err,
		"Error: failed to run main module\n\nCaused by:\n"
		"    wasm trap: wasm `unreachable` instruction executed\n"
	);
	check(outcome(&p, &st) == OUT_TRAP, "a guest trap stays a trap");
	p.err[0] = '\0';
	p.code = 125;
	check(outcome(&p, &st) == OUT_DOCKER, "docker exit 125");
}

static void fake_docker(const char* path, const char* body) {
	FILE* f = fopen(path, "w");
	fprintf(f, "#!/bin/sh\n%s\n", body);
	fclose(f);
	chmod(path, 0700);
}

// a restart kills the earlier daemon's dyn containers and leaves its own and unrelated ones
static void test_kill_stale(void) {
	char dir[128], docker[160], killed[160];
	snprintf(dir, sizeof dir, "/tmp/dm-dyn-stale-%ld", (long) getpid());
	mkdir(dir, 0700);
	snprintf(docker, sizeof docker, "%s/docker", dir);
	snprintf(killed, sizeof killed, "%s/killed", dir);
	fake_docker(
		docker, "case $1 in ps) printf 'derived-dyn-111-1\\nderived-dyn-222-3\\nother-1\\n' ;;\n"
				"kill) echo \"$2\" >> \"$(dirname \"$0\")/killed\" ;; esac"
	);
	check(dm_dyn_kill_stale(docker, 222) == 1, "one stale container");
	char line[256] = "";
	FILE* f = fopen(killed, "r");
	if (f) {
		size_t k = fread(line, 1, sizeof line - 1, f);
		line[k] = 0;
		fclose(f);
	}
	check(!strcmp(line, "derived-dyn-111-1\n"), "only the other pid's container is killed");
	fake_docker(docker, "exit 1");
	check(dm_dyn_kill_stale(docker, 222) == -1, "docker ps failing is reported");
}

static void test_rootless(void) {
	char dir[128], a[192], b[192], c[192];
	snprintf(dir, sizeof dir, "/tmp/dm-dyn-rootless-%ld", (long) getpid());
	mkdir(dir, 0700);
	snprintf(a, sizeof a, "%s/rootless", dir);
	snprintf(b, sizeof b, "%s/rootful", dir);
	snprintf(c, sizeof c, "%s/broken", dir);
	fake_docker(a, "echo '[name=seccomp,profile=builtin name=rootless name=cgroupns]'");
	fake_docker(b, "echo '[name=apparmor name=seccomp,profile=builtin name=cgroupns]'");
	fake_docker(c, "echo 'Cannot connect to the Docker daemon' >&2; exit 1");
	check(docker_is_rootless(a) == 1, "rootless docker detected");
	check(docker_is_rootless(b) == 0, "rootful docker detected");
	check(docker_is_rootless(c) == -1, "docker info failure is unknown");
	check(docker_is_rootless("/nonexistent/docker") == -1, "missing docker is unknown");
}

// a replay that differs only in memory size reports the size apart from the differing content
static void test_differing_pages(void) {
	dm_mem a = {0}, b = {0};
	check(dm_mem_init(&a, 65536) == DM_OK && dm_mem_init(&b, 131072) == DM_OK, "mems");
	dm_mem_page_rw(&a, 1)[7] = 9;
	dm_mem_page_rw(&b, 1)[7] = 9;
	int sd = 0;
	check(differing_pages(&a, &b, &sd) == 0 && sd == 1, "same content, different size");
	dm_mem_page_rw(&b, 20)[0] = 1; // a holds 16 pages of 4 KiB
	check(
		differing_pages(&a, &b, &sd) == 0,
		"pages past the shorter memory are not counted as differing"
	);
	dm_mem_page_rw(&b, 1)[7] = 8;
	check(differing_pages(&a, &b, &sd) == 1, "one differing page");
	dm_mem_free(&a);
	dm_mem_free(&b);
}

static void test_json(void) {
	dm_dyn_result r = {0};
	snprintf(r.input, sizeof r.input, "%s", "help");
	snprintf(r.note, sizeof r.note, "say \"hi\"\\\n");
	r.snaps = calloc(1, sizeof *r.snaps);
	snprintf(r.snaps[0].path, sizeof r.snaps[0].path, "/out/fuel-20.coredump");
	r.snaps[0].parent = -1;
	r.nsnaps = 1;
	dm_buf b = {0};
	check(dm_dyn_result_to_json(&r, &b) == DM_OK, "json writes");
	dm_buf_put(&b, "\0", 1);
	check(strstr((char*) b.p, "\"note\":\"say \\\"hi\\\"\\\\\\u000a\"") != NULL, "note escaped");
	check(strstr((char*) b.p, "\"path\":\"fuel-20.coredump\"") != NULL, "snap basename");
	dm_buf_free(&b);
	dm_dyn_result_free(&r);
}

// #region quality

static unsigned env_of(const char* fixture) {
	size_t n;
	uint8_t* b = (uint8_t*) slurp(fixture, &n);
	dm_scan s;
	check(scan_module(b, n, &s) == DM_OK, "scan parses fixture");
	unsigned m = s.env_mask;
	scan_free(&s);
	free(b);
	return m;
}

static void test_env_mask(void) {
	check(env_of("tests/fixtures/wat-dyn/work.wasm") == 0, "work declares no environment imports");
	check(env_of("tests/fixtures/wat-dyn/random.wasm") == DM_ENV_RANDOM, "random_get is E > 0");
	check(env_of("tests/fixtures/wat-dyn/sleep.wasm") == DM_ENV_POLL, "poll_oneoff is E > 0");
	check(
		env_of("tests/fixtures/wat-dyn/imports-env.wasm") == 0,
		"a non-wasi import is not a wasi environment import"
	);
}

static dm_mem mem_with(uint32_t pages, const uint32_t* set, size_t nset) {
	dm_mem m;
	check(dm_mem_init(&m, (uint64_t) pages * DM_PAGE) == DM_OK, "mem init");
	for (size_t i = 0; i < nset; i++) dm_mem_page_rw(&m, set[i])[7] = (uint8_t) (i + 1);
	return m;
}

static void test_pages_changed(void) {
	uint32_t base[] = {0, 3}, more[] = {0, 3, 5, 9};
	dm_mem img = mem_with(16, base, 2), same = mem_with(16, base, 2), grown = mem_with(16, more, 4);
	check(dm_dyn_pages_changed(&same, &img) == 0, "identical memories differ in no page");
	check(dm_dyn_pages_changed(&grown, &img) == 2, "two pages beyond the image");
	// a page that was written and then zeroed again is not a change
	dm_mem back = mem_with(16, base, 2);
	dm_mem_page_rw(&back, 11)[0] = 1;
	memset(dm_mem_page_rw(&back, 11), 0, DM_PAGE);
	check(dm_dyn_pages_changed(&back, &img) == 0, "a zeroed page equals the absent one");
	// a snapshot larger than the image: the extra pages count when non-zero
	uint32_t big[] = {0, 3, 20};
	dm_mem larger = mem_with(32, big, 3);
	check(dm_dyn_pages_changed(&larger, &img) == 1, "a non-zero page past the image's end counts");
	// a changed byte on a shared page counts once
	dm_mem_page_rw(&same, 3)[100] ^= 0xff;
	check(dm_dyn_pages_changed(&same, &img) == 1, "one byte on one page is one page");
	dm_mem_free(&img);
	dm_mem_free(&same);
	dm_mem_free(&grown);
	dm_mem_free(&back);
	dm_mem_free(&larger);
}

static void test_q_level(void) {
	dm_qcfg c = {.q2_fuel = 1ull << 24, .q3_fuel = 1ull << 26, .q2_pages = 16, .q3_pages = 256};
	check(dm_q_level(&c, 0, 0, -1) == 1, "no snapshot is Q1");
	check(dm_q_level(&c, 0, 1ull << 40, 9999) == 1, "no snapshot is Q1 whatever else is recorded");
	check(dm_q_level(&c, 4, 1ull << 26, 256) == 3, "both cut-offs reached is Q3");
	check(dm_q_level(&c, 4, (1ull << 26) - 1, 256) == 2, "one fuel unit short of q3_fuel is Q2");
	check(dm_q_level(&c, 4, 1ull << 26, 255) == 2, "one page short of q3_pages is Q2");
	check(dm_q_level(&c, 4, 1ull << 30, -1) == 2, "unknown pages cannot reach Q3");
	check(dm_q_level(&c, 4, 1ull << 22, 3) == 2, "a startup path is Q2");
	check(dm_q_startup(&c, 1, (1ull << 24) - 1, 500) == 1, "exit under q2_fuel is a startup path");
	check(dm_q_startup(&c, 1, 1ull << 24, 500) == 0, "exit at q2_fuel is not");
	check(dm_q_startup(&c, 0, 1ull << 30, 15) == 1, "under q2_pages is a startup path");
	check(dm_q_startup(&c, 0, 1ull << 30, 16) == 0, "q2_pages changed is not");
	check(dm_q_startup(&c, 0, 1ull << 30, -1) == 0, "unknown pages are not a startup path");
	// the cut-offs are the settings: moving them moves the level
	c.q3_fuel = 1ull << 20;
	check(dm_q_level(&c, 4, 1ull << 22, 300) == 3, "a lower q3_fuel promotes the same run");
}

static void test_obs_json(void) {
	dm_dyn_obs o = {
		.stdout_bytes = 6,
		.stderr_bytes = 120,
		.fuel_lo = 1ull << 21,
		.fuel_hi = 1ull << 22,
		.env_mask = DM_ENV_CLOCK | DM_ENV_POLL
	};
	dm_buf b = {0};
	check(dm_dyn_obs_json(&o, &b) == DM_OK, "obs json");
	dm_buf_put(&b, "\0", 1);
	check(
		!strcmp(
			(char*) b.p,
			"\"stdout_bytes\":6,\"stderr_bytes\":120,\"fuel_lo\":2097152,\"fuel_hi\":4194304,"
			"\"env_mask\":6"
		),
		"obs members"
	);
	dm_buf_free(&b);
}

// #endregion

// #region slow

static int slow_enabled(void) {
	return getenv("DM_SLOW") && getenv("DM_SLOW")[0] == '1' && getenv("DM_WASMTIME");
}

static dm_dyn_cfg slow_cfg(const char* out) {
	dm_dyn_cfg c = {
		.wasmtime = getenv("DM_WASMTIME"),
		.docker = "docker",
		.image = "ubuntu:24.04",
		.out_dir = out,
		.timeout_s = 30,
		.max_memory = 1ull << 30,
		.fuel_lo_log2 = 20,
		.fuel_hi_log2 = 22,
		.growth_steps = 0
	};
	return c;
}

static void run_fixture(const char* fixture, dm_dyn_cfg* c, dm_dyn_result* r, const char* input) {
	dm_error err = {0};
	int rc = dm_dyn_run(c, fixture, input, r, &err);
	if (rc) fprintf(stderr, "dm_dyn_run: %s (%d)\n", err.msg, rc);
	check(rc == DM_OK, "dm_dyn_run returned ok");
	dm_buf b = {0};
	dm_dyn_result_to_json(r, &b);
	printf("%.*s\n", (int) b.n, (char*) b.p);
	dm_buf_free(&b);
}

static void test_slow(void) {
	char dir[128];
	snprintf(dir, sizeof dir, "/tmp/dm-dyn-test-%ld", (long) getpid());
	mkdir(dir, 0700);
	check(access(dir, W_OK) == 0, "scratch dir");
	dm_dyn_cfg c;
	dm_dyn_result r;
	char wp[256];

	// work: exits at some budget, the fuel ladder gives coredumps before it
	snprintf(wp, sizeof wp, "tests/fixtures/wat-dyn/work.wasm");
	c = slow_cfg(dir);
	c.fuel_hi_log2 = 25; // work.wasm needs between 2^24 and 2^25 fuel
	run_fixture(wp, &c, &r, "noargs");
	check(r.nsnaps >= 4 && r.exited, "work fuel ladder: four or more coredumps, then exits");
	dm_dyn_result_free(&r);

	// pattern: writes then spins; two budgets with identical memory
	snprintf(wp, sizeof wp, "tests/fixtures/wat-dyn/pattern.wasm");
	c.fuel_lo_log2 = 20;
	c.fuel_hi_log2 = 21;
	run_fixture(wp, &c, &r, "noargs");
	check(r.determinism == 1 && r.det_pages_differ == 0, "pattern replays identically");
	dm_dyn_result_free(&r);

	// random-spin: random_get output differs between runs on page 0
	snprintf(wp, sizeof wp, "tests/fixtures/wat-dyn/random-spin.wasm");
	run_fixture(wp, &c, &r, "noargs");
	check(r.determinism == 0 && r.det_pages_differ == 1, "random page is nondeterministic");
	dm_dyn_result_free(&r);

	// growth: a guest that aborts on a failed grow (like libc's oom path) dumps at each limit
	snprintf(wp, sizeof wp, "tests/fixtures/wat-dyn/grow.wasm");
	c.growth_steps = 4;
	c.max_memory = 1ull << 20;
	run_fixture(wp, &c, &r, "noargs");
	int ngrow = 0, sizes_ok = 1;
	for (size_t k = 0; k < r.nsnaps; k++) {
		if (r.snaps[k].ladder != 1) continue;
		dm_mem gm = {0};
		dm_error ge = {0};
		if (dm_coredump_load(r.snaps[k].path, &gm, &ge) || gm.size != (65536ull << ngrow))
			sizes_ok = 0;
		dm_mem_free(&gm);
		ngrow++;
	}
	check(ngrow == 4, "four growth snapshots");
	check(sizes_ok, "each growth snapshot holds exactly its limit's memory");
	dm_dyn_result_free(&r);
	// a guest that ignores the failed grow gives no growth snapshot
	snprintf(wp, sizeof wp, "tests/fixtures/wat-dyn/grow-graceful.wasm");
	run_fixture(wp, &c, &r, "noargs");
	int ngraceful = 0;
	for (size_t k = 0; k < r.nsnaps; k++) ngraceful += r.snaps[k].ladder == 1;
	check(ngraceful == 0, "graceful grow failure gives no growth snapshot");
	dm_dyn_result_free(&r);

	// sleep: wasmtime's own timeout ends the run
	snprintf(wp, sizeof wp, "tests/fixtures/wat-dyn/sleep.wasm");
	c = slow_cfg(dir);
	c.timeout_s = 2;
	c.fuel_lo_log2 = c.fuel_hi_log2 = 20;
	run_fixture(wp, &c, &r, "noargs");
	check(strstr(r.note, "timeout") != NULL, "sleep is killed at the timeout");
	check(r.wall_s < 12, "sleep stops near the timeout");
	dm_dyn_result_free(&r);

	// the docker-level kill ends a run that wasmtime's own 30 s timeout would still be running
	snprintf(wp, sizeof wp, "tests/fixtures/wat-dyn/sleep.wasm");
	c = slow_cfg(dir);
	c.fuel_lo_log2 = c.fuel_hi_log2 = 20;
	kill_after_s = 1;
	run_fixture(wp, &c, &r, "noargs");
	check(strstr(r.note, "timeout") != NULL && r.wall_s < 10, "docker kill ends the sleep");
	kill_after_s = 0;
	dm_dyn_result_free(&r);
	// a guest that writes six bytes to stdout and exits at the first budget: stdout is counted, no
	// snapshot
	static const uint8_t hello[] = {
		0,    'a',  's', 'm',  1,    0,   0,    0,   1,    12,  2,    0x60, 4,   0x7f, 0x7f,
		0x7f, 0x7f, 1,   0x7f, 0x60, 0,   0,    2,   35,   1,   22,   'w',  'a', 's',  'i',
		'_',  's',  'n', 'a',  'p',  's', 'h',  'o', 't',  '_', 'p',  'r',  'e', 'v',  'i',
		'e',  'w',  '1', 8,    'f',  'd', '_',  'w', 'r',  'i', 't',  'e',  0,   0,    3,
		2,    1,    1,   5,    3,    1,   0,    1,   7,    19,  2,    6,    '_', 's',  't',
		'a',  'r',  't', 0,    1,    6,   'm',  'e', 'm',  'o', 'r',  'y',  2,   0,    10,
		16,   1,    14,  0,    0x41, 1,   0x41, 0,   0x41, 1,   0x41, 0xe4, 0,   0x10, 0,
		0x1a, 0x0b, 11,  20,   1,    0,   0x41, 0,   0x0b, 14,  8,    0,    0,   0,    6,
		0,    0,    0,   'h',  'e',  'l', 'l',  'o', '\n'
	};
	snprintf(wp, sizeof wp, "%s/hello.wasm", dir);
	{
		FILE* hf = fopen(wp, "wb");
		check(
			hf != NULL && fwrite(hello, 1, sizeof hello, hf) == sizeof hello, "write hello module"
		);
		fclose(hf);
	}
	c = slow_cfg(dir);
	dm_dyn_obs ob;
	dm_error herr = {0};
	check(dm_dyn_run_obs(&c, wp, "noargs", &r, &ob, &herr) == DM_OK, "hello runs");
	check(r.exited && r.nsnaps == 0, "hello exits without a snapshot");
	check(ob.stdout_bytes == 6, "hello wrote six bytes to stdout");
	check(ob.fuel_lo == 0 && ob.fuel_hi == (1ull << 20), "hello exited at the first budget");
	check(
		dm_q_level(&(dm_qcfg){1ull << 24, 1ull << 26, 16, 256}, (int) r.nsnaps, ob.fuel_lo, -1) ==
			1,
		"hello is Q1"
	);
	dm_dyn_result_free(&r);
	// work: snapshots and then an exit; the exit budget bounds the fuel from above, the last trap
	// from below
	snprintf(wp, sizeof wp, "tests/fixtures/wat-dyn/work.wasm");
	c = slow_cfg(dir);
	c.fuel_hi_log2 = 25;
	check(
		dm_dyn_run_obs(&c, wp, "noargs", &r, &ob, &herr) == DM_OK && r.exited, "work runs to exit"
	);
	check(
		ob.fuel_lo == r.last_trapped_fuel && ob.fuel_hi == 2 * ob.fuel_lo,
		"work exited at the next budget up"
	);
	check(ob.stdout_bytes == 0 && ob.stderr_bytes == 0, "work writes nothing");
	check(ob.env_mask == 0, "work has no environment imports");
	dm_dyn_result_free(&r);
	// random-spin: never exits, its env mask names random_get, stderr carries the trap text
	snprintf(wp, sizeof wp, "tests/fixtures/wat-dyn/random-spin.wasm");
	c = slow_cfg(dir);
	c.fuel_hi_log2 = 21;
	check(
		dm_dyn_run_obs(&c, wp, "noargs", &r, &ob, &herr) == DM_OK && !r.exited,
		"random-spin does not exit"
	);
	check(
		ob.env_mask == DM_ENV_RANDOM && ob.fuel_lo == (1ull << 21) && ob.fuel_hi == (1ull << 21),
		"random-spin bounds"
	);
	check(ob.stderr_bytes > 0, "the fuel trap leaves text on stderr");
	dm_dyn_result_free(&r);
	printf("slow: done under %s\n", dir);
}

// #endregion

static void test_trap_reason(void) {
	char w[96];
	dm_dyn_trap_reason(
		"Error: failed to run main module\n\nCaused by:\n    0: failed to invoke command default\n"
		"    1: error while executing at wasm backtrace:\n    2: wasm trap: call stack exhausted\n",
		w, sizeof w
	);
	check(!strcmp(w, "wasm trap: call stack exhausted"), "the wasm trap line wins");
	dm_dyn_trap_reason(
		"Error: failed to run main module\n\nCaused by:\n    0: failed to compile\n"
		"    1: function too large\n",
		w, sizeof w
	);
	check(!strcmp(w, "1: function too large"), "else the last numbered cause");
	dm_dyn_trap_reason(
		"Error: failed to parse WebAssembly module\n\nCaused by:\n    data segments count "
		"exceeds limit of 100000 (at offset 0x38e129b)\n",
		w, sizeof w
	);
	check(
		!strcmp(w, "data segments count exceeds limit of 100000 (at offset 0x38e129b)"),
		"an unnumbered cause is kept"
	);
	dm_dyn_trap_reason("Error: out of memory\n", w, sizeof w);
	check(!strcmp(w, "Error: out of memory"), "else the error line");
	dm_dyn_trap_reason(
		"Error: failed to parse WebAssembly module\n\n  expected `(`\n  more\n", w, sizeof w
	);
	check(
		!strcmp(w, "Error: failed to parse WebAssembly module | expected `(`"),
		"a bare error line keeps the next non-blank line"
	);
	dm_dyn_trap_reason("nothing useful\n", w, sizeof w);
	check(w[0] == 0, "no reason");
	dm_dyn_trap_reason("wasm trap: a very long reason that goes on", w, 8);
	check(strlen(w) == 7, "bounded");
}

int main(void) {
	test_classify();
	test_scan_refuses_garbage();
	test_inputs();
	test_argv();
	test_compile_limit();
	test_outcome();
	test_trap_reason();
	test_rootless();
	test_kill_stale();
	test_differing_pages();
	test_json();
	test_env_mask();
	test_pages_changed();
	test_q_level();
	test_obs_json();
	if (slow_enabled()) test_slow();
	printf("test_dyn: %d checks passed%s\n", checks, slow_enabled() ? " (slow included)" : "");
	return 0;
}
