#include "ctl.h"
#include "../../vendor/cjson/cJSON.h"
#include "../../vendor/zstd/lib/zstd.h"
#include "adapt.h"
#include "log.h"
#include "m13.h"
#include "m13sim.h"
#include "p4d13.h"
#include "p4extent.h"
#include "p4ladder.h"
#include "p4pack.h"
#include "p4prov.h"
#include "p4zend.h"
#include "pools.h"
#include "safeio.h"
#include "scheduler.h"
#include "shard.h"
#include "stage.h"
#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define UNBUILT 2

// #region shared

static dm_db* open_db(void) {
	char p[PATH_MAX];
	dm_error e;
	dm_db* db = NULL;
	dm_path(p, sizeof p, "state/engine.db");
	if (dm_db_open(p, &db, &e)) {
		fprintf(stderr, "db: %s\n", e.msg);
		return NULL;
	}
	return db;
}

int dm_daemon_alive(int* pid) {
	char p[PATH_MAX], b[32] = {0};
	dm_path(p, sizeof p, "state/daemon.pid");
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return 0;
	if (read(fd, b, sizeof b - 1) < 0) b[0] = 0;
	if (pid) *pid = atoi(b);
	int alive = flock(fd, LOCK_SH | LOCK_NB) != 0;
	if (!alive) flock(fd, LOCK_UN);
	close(fd);
	return alive;
}

static int known_stage(const char* s) {
	const char* const* names;
	int n = dm_stage_names(&names);
	for (int i = 0; i < n; i++)
		if (strcmp(names[i], s) == 0) return 1;
	return strcmp(s, "discovery") == 0 || strcmp(s, "analysis") == 0;
}

static const char* flag_val(int argc, char** argv, const char* flag) {
	for (int i = 0; i < argc - 1; i++)
		if (strcmp(argv[i], flag) == 0) return argv[i + 1];
	return NULL;
}

static int has_flag(int argc, char** argv, const char* flag) {
	for (int i = 0; i < argc; i++)
		if (strcmp(argv[i], flag) == 0) return 1;
	return 0;
}

static void fmt_dur(char* out, size_t n, double s) {
	if (s < 0)
		snprintf(out, n, "-");
	else if (s < 90)
		snprintf(out, n, "%.0fs", s);
	else if (s < 5400)
		snprintf(out, n, "%.0fm", s / 60);
	else if (s < 172800)
		snprintf(out, n, "%.1fh", s / 3600);
	else
		snprintf(out, n, "%.1fd", s / 86400);
}

// #endregion

// #region status and progress

typedef struct {
	const char* name;
	dm_counts c;
	double rate, eta;
	int paused, not_built;
} srow;

static int collect_stage(dm_db* db, const char* name, srow* r) {
	char k[64], v[64];
	r->name = name;
	dm_stage_counts(db, name, &r->c);
	snprintf(k, sizeof k, "rate:%s", name);
	r->rate = dm_ctl_get(db, k, v, sizeof v) ? 0 : atof(v);
	int64_t remaining = r->c.pending + r->c.running;
	r->eta = r->rate > 0.01 ? (double) remaining / r->rate * 3600.0 : -1;
	snprintf(k, sizeof k, "pause:%s", name);
	r->paused = dm_ctl_i64(db, k, 0) == 1 || dm_ctl_i64(db, "pause:all", 0) == 1;
	snprintf(k, sizeof k, "notbuilt:%s", name);
	r->not_built = dm_ctl_get(db, k, v, sizeof v) == 0;
	return 0;
}

static int periodic_state(dm_db* db, const char* name, srow* r) {
	memset(r, 0, sizeof *r);
	r->name = name;
	char k[64], v[16];
	snprintf(k, sizeof k, "pause:%s", name);
	r->paused = dm_ctl_i64(db, k, 0) == 1 || dm_ctl_i64(db, "pause:all", 0) == 1;
	snprintf(k, sizeof k, "notbuilt:%s", name);
	r->not_built = dm_ctl_get(db, k, v, sizeof v) == 0;
	return 0;
}

static const char* profile_str(cJSON* pr, const char* k) {
	cJSON* x = cJSON_GetObjectItemCaseSensitive(pr, k);
	return cJSON_IsString(x) ? x->valuestring : "";
}

// "profile: night until 07:00 CST (23:00-07:00 America/Chicago): cpu_slots=12,..."
static void print_profile(FILE* f, cJSON* pr) {
	if (!pr) return;
	char when[32] = "";
	cJSON* u = cJSON_GetObjectItemCaseSensitive(pr, "until");
	if (cJSON_IsNumber(u) && u->valuedouble > 0) {
		time_t t = (time_t) u->valuedouble;
		struct tm tm;
		localtime_r(&t, &tm);
		strftime(when, sizeof when, "%a %H:%M %Z", &tm);
	}
	const char* name = profile_str(pr, "name");
	if (strcmp(profile_str(pr, "night"), "on") != 0)
		fprintf(f, "\nprofile: day (night off)\n");
	else if (!strcmp(name, "night"))
		fprintf(
			f, "\nprofile: night until %s (%s %s): %s\n", when, profile_str(pr, "window"),
			profile_str(pr, "tz"), profile_str(pr, "overrides")
		);
	else {
		cJSON* sk = cJSON_GetObjectItemCaseSensitive(pr, "skip_until");
		int skipping = cJSON_IsNumber(sk) && sk->valuedouble > (double) dm_now();
		fprintf(
			f, "\nprofile: day until %s (%s %s)%s\n", when, profile_str(pr, "window"),
			profile_str(pr, "tz"), skipping ? ", tonight skipped" : ""
		);
	}
}

static cJSON* status_json(dm_db* db) {
	cJSON* o = cJSON_CreateObject();
	int pid = 0;
	int alive = dm_daemon_alive(&pid);
	char v[512];
	int64_t now = dm_now();
	cJSON* d = cJSON_AddObjectToObject(o, "daemon");
	cJSON_AddBoolToObject(d, "alive", alive);
	cJSON_AddNumberToObject(d, "pid", pid);
	cJSON_AddStringToObject(
		d, "state", dm_ctl_get(db, "daemon:state", v, sizeof v) ? "never started" : v
	);
	int64_t hb = dm_ctl_i64(db, "daemon:hb", 0);
	cJSON_AddNumberToObject(d, "heartbeat_age_s", hb ? (double) (now - hb) : -1);
	int64_t st = dm_ctl_i64(db, "daemon:started", 0);
	cJSON_AddNumberToObject(d, "uptime_s", alive && st ? (double) (now - st) : 0);
	int64_t run = dm_ctl_i64(db, "run", 0);
	cJSON* r = cJSON_AddObjectToObject(o, "run");
	cJSON_AddNumberToObject(r, "id", (double) run);
	dm_db_str(db, v, sizeof v, "SELECT label FROM runs WHERE id=?", "l", run);
	cJSON_AddStringToObject(r, "label", v);
	cJSON_AddBoolToObject(
		r, "archived", dm_db_i64(db, 0, "SELECT archived FROM runs WHERE id=?", "l", run) != 0
	);

	cJSON* sa = cJSON_AddArrayToObject(o, "stages");
	const char* const* names;
	int n = dm_stage_names(&names);
	int64_t resolving = 0;
	for (int i = 0; i < n; i++) {
		srow s;
		collect_stage(db, names[i], &s);
		if (i == 0) resolving = s.c.pending + s.c.running;
		cJSON* e = cJSON_CreateObject();
		cJSON_AddStringToObject(e, "name", s.name);
		cJSON_AddNumberToObject(e, "pending", (double) s.c.pending);
		cJSON_AddNumberToObject(e, "running", (double) s.c.running);
		cJSON_AddNumberToObject(e, "done", (double) s.c.done);
		cJSON_AddNumberToObject(e, "failed", (double) s.c.failed);
		cJSON_AddNumberToObject(e, "discarded", (double) s.c.discarded);
		cJSON_AddNumberToObject(e, "rate_per_hour", s.rate);
		if (s.eta >= 0)
			cJSON_AddNumberToObject(e, "eta_s", s.eta);
		else
			cJSON_AddNullToObject(e, "eta_s");
		cJSON_AddBoolToObject(e, "total_still_growing", i > 0 && resolving > 0);
		cJSON_AddBoolToObject(e, "paused", s.paused);
		cJSON_AddBoolToObject(e, "not_built", s.not_built);
		cJSON_AddItemToArray(sa, e);
	}
	static const char* const periodic[] = {"discovery", "analysis"};
	for (int i = 0; i < 2; i++) {
		srow s;
		periodic_state(db, periodic[i], &s);
		cJSON* e = cJSON_CreateObject();
		cJSON_AddStringToObject(e, "name", s.name);
		cJSON_AddBoolToObject(e, "paused", s.paused);
		cJSON_AddBoolToObject(e, "not_built", s.not_built);
		cJSON_AddItemToArray(sa, e);
	}

	dm_tz_init(db);
	cJSON* pr = cJSON_AddObjectToObject(o, "profile");
	int64_t until = 0;
	int night = dm_night_state(db, now, &until);
	cJSON_AddStringToObject(pr, "name", night ? "night" : "day");
	cJSON_AddNumberToObject(pr, "until", (double) until);
	cJSON_AddNumberToObject(pr, "skip_until", (double) dm_ctl_i64(db, "night_skip_until", 0));
	dm_set_get(db, "night", v, sizeof v);
	cJSON_AddStringToObject(pr, "night", v);
	dm_set_get(db, "night_window", v, sizeof v);
	cJSON_AddStringToObject(pr, "window", v);
	dm_set_get(db, "night_tz", v, sizeof v);
	cJSON_AddStringToObject(pr, "tz", v);
	dm_set_get(db, "night_profile", v, sizeof v);
	cJSON_AddStringToObject(pr, "overrides", v);

	cJSON* g = cJSON_AddObjectToObject(o, "governor");
	cJSON_AddNumberToObject(g, "mask", (double) dm_ctl_i64(db, "gov:mask", 0));
	cJSON* ta = cJSON_AddArrayToObject(g, "trips");
	char trips[2048];
	if (dm_ctl_get(db, "gov:trips", trips, sizeof trips) == 0) {
		for (char *save = NULL, *l = strtok_r(trips, "\n", &save); l;
			 l = strtok_r(NULL, "\n", &save)) {
			char* b1 = strchr(l, '|');
			char* b2 = b1 ? strchr(b1 + 1, '|') : NULL;
			if (!b2) continue;
			*b1 = *b2 = 0;
			cJSON* e = cJSON_CreateObject();
			cJSON_AddStringToObject(e, "name", l);
			cJSON_AddStringToObject(e, "reason", b2 + 1);
			cJSON_AddItemToArray(ta, e);
		}
	}

	cJSON* di = cJSON_AddObjectToObject(o, "discovery");
	int64_t epoch = dm_db_i64(db, -1, "SELECT max(epoch) FROM discovery", "");
	cJSON_AddNumberToObject(di, "epoch", (double) epoch);
	if (epoch >= 0 &&
		dm_db_str(
			db, trips, sizeof trips, "SELECT json FROM discovery WHERE epoch=?", "l", epoch
		) == 0) {
		cJSON* j = cJSON_Parse(trips);
		cJSON* ev = j ? cJSON_GetObjectItemCaseSensitive(j, "evaluated") : NULL;
		cJSON* li = j ? cJSON_GetObjectItemCaseSensitive(j, "last_improvement_at") : NULL;
		if (cJSON_IsNumber(ev))
			cJSON_AddNumberToObject(di, "evaluated", ev->valuedouble);
		else
			cJSON_AddNullToObject(di, "evaluated");
		if (cJSON_IsNumber(li))
			cJSON_AddNumberToObject(di, "since_last_improvement_s", (double) now - li->valuedouble);
		else
			cJSON_AddNullToObject(di, "since_last_improvement_s");
		cJSON_Delete(j);
	}

	cJSON* dk = cJSON_AddObjectToObject(o, "disk");
	struct statvfs sv;
	if (statvfs(dm_root(), &sv) == 0)
		cJSON_AddNumberToObject(dk, "root_free_bytes", (double) sv.f_bavail * (double) sv.f_frsize);
	if (statvfs("/", &sv) == 0)
		cJSON_AddNumberToObject(dk, "sys_free_bytes", (double) sv.f_bavail * (double) sv.f_frsize);
	cJSON* sp = cJSON_AddObjectToObject(o, "spool");
	cJSON_AddNumberToObject(sp, "bytes", (double) dm_spool_size(db));
	cJSON_AddNumberToObject(
		sp, "files",
		(double) dm_db_i64(db, 0, "SELECT count(*) FROM spool_files WHERE reaped=0", "")
	);
	cJSON* r2 = cJSON_AddObjectToObject(o, "r2");
	cJSON_AddNumberToObject(
		r2, "uploaded_objects",
		(double) dm_db_i64(db, 0, "SELECT count(*) FROM shards WHERE status='uploaded'", "")
	);
	cJSON_AddNumberToObject(
		r2, "uploaded_bytes",
		(double) dm_db_i64(
			db, 0, "SELECT COALESCE(SUM(bytes),0) FROM shards WHERE status='uploaded'", ""
		)
	);
	cJSON_AddNumberToObject(
		r2, "waiting_shards",
		(double)
			dm_db_i64(db, 0, "SELECT count(*) FROM shards WHERE status IN ('sealed','running')", "")
	);
	cJSON_AddStringToObject(
		r2, "status", dm_ctl_get(db, "r2:status", v, sizeof v) ? "not checked" : v
	);
	dm_set_get(db, "reap_mode", v, sizeof v);
	cJSON_AddStringToObject(o, "reap_mode", v);
	return o;
}

static void status_text(dm_db* db, FILE* f) {
	cJSON* o = status_json(db);
	cJSON* d = cJSON_GetObjectItemCaseSensitive(o, "daemon");
	char dur[32];
	fmt_dur(dur, sizeof dur, cJSON_GetObjectItemCaseSensitive(d, "uptime_s")->valuedouble);
	int alive = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(d, "alive"));
	double hb = cJSON_GetObjectItemCaseSensitive(d, "heartbeat_age_s")->valuedouble;
	cJSON* run = cJSON_GetObjectItemCaseSensitive(o, "run");
	if (alive)
		fprintf(
			f, "daemon: running pid %.0f uptime %s heartbeat %.0fs ago (%s)\n",
			cJSON_GetObjectItemCaseSensitive(d, "pid")->valuedouble, dur, hb,
			cJSON_GetObjectItemCaseSensitive(d, "state")->valuestring
		);
	else if (hb >= 0)
		fprintf(
			f, "daemon: NOT RUNNING; last heartbeat %.0fs ago (state: %s)\n", hb,
			cJSON_GetObjectItemCaseSensitive(d, "state")->valuestring
		);
	else
		fprintf(f, "daemon: NOT RUNNING; it has never started\n");
	fprintf(
		f, "run: %.0f %s%s\n", cJSON_GetObjectItemCaseSensitive(run, "id")->valuedouble,
		cJSON_GetObjectItemCaseSensitive(run, "label")->valuestring,
		cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(run, "archived")) ? " (archived)" : ""
	);
	fprintf(
		f, "\n%-10s %9s %7s %9s %7s %9s %10s %9s\n", "stage", "pending", "running", "done",
		"failed", "discarded", "per hour", "eta"
	);
	cJSON* e;
	cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(o, "stages")) {
		const char* nm = cJSON_GetObjectItemCaseSensitive(e, "name")->valuestring;
		const char* flags =
			cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(e, "not_built")) ? " not built yet"
			: cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(e, "paused"))  ? " paused"
																		   : "";
		if (!cJSON_HasObjectItem(e, "pending")) {
			fprintf(f, "%-10s (periodic)%s\n", nm, flags);
			continue;
		}
		double eta = cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(e, "eta_s"))
						 ? cJSON_GetObjectItemCaseSensitive(e, "eta_s")->valuedouble
						 : -1;
		char ed[32];
		fmt_dur(ed, sizeof ed, eta);
#define N(k) cJSON_GetObjectItemCaseSensitive(e, k)->valuedouble
		fprintf(
			f, "%-10s %9.0f %7.0f %9.0f %7.0f %9.0f %10.1f %9s%s%s\n", nm, N("pending"),
			N("running"), N("done"), N("failed"), N("discarded"), N("rate_per_hour"), ed,
			cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(e, "total_still_growing"))
				? " (total growing)"
				: "",
			flags
		);
	}
	print_profile(f, cJSON_GetObjectItemCaseSensitive(o, "profile"));
	cJSON* g = cJSON_GetObjectItemCaseSensitive(o, "governor");
	cJSON* trips = cJSON_GetObjectItemCaseSensitive(g, "trips");
	if (cJSON_GetArraySize(trips) == 0)
		fprintf(f, "\ngovernor: no trips\n");
	else {
		fprintf(f, "\ngovernor trips:\n");
		cJSON_ArrayForEach(e, trips) fprintf(
			f, "  %s: %s\n", cJSON_GetObjectItemCaseSensitive(e, "name")->valuestring,
			cJSON_GetObjectItemCaseSensitive(e, "reason")->valuestring
		);
	}
	cJSON* di = cJSON_GetObjectItemCaseSensitive(o, "discovery");
	double ep = cJSON_GetObjectItemCaseSensitive(di, "epoch")->valuedouble;
	if (ep < 0)
		fprintf(f, "discovery: no epoch yet\n");
	else {
		cJSON* ev = cJSON_GetObjectItemCaseSensitive(di, "evaluated");
		cJSON* si = cJSON_GetObjectItemCaseSensitive(di, "since_last_improvement_s");
		char sd[32];
		fmt_dur(sd, sizeof sd, cJSON_IsNumber(si) ? si->valuedouble : -1);
		fprintf(
			f, "discovery: epoch %.0f, candidates evaluated %s, since last improvement %s\n", ep,
			cJSON_IsNumber(ev) ? "known" : "unknown", sd
		);
		if (cJSON_IsNumber(ev)) fprintf(f, "  evaluated: %.0f\n", ev->valuedouble);
	}
	cJSON* dk = cJSON_GetObjectItemCaseSensitive(o, "disk");
	cJSON* sp = cJSON_GetObjectItemCaseSensitive(o, "spool");
	cJSON* r2 = cJSON_GetObjectItemCaseSensitive(o, "r2");
	char a[32], b[32], c[32], u[32];
	dm_fmt_size(
		a, sizeof a, (uint64_t) cJSON_GetObjectItemCaseSensitive(dk, "root_free_bytes")->valuedouble
	);
	dm_fmt_size(
		b, sizeof b, (uint64_t) cJSON_GetObjectItemCaseSensitive(dk, "sys_free_bytes")->valuedouble
	);
	dm_fmt_size(c, sizeof c, (uint64_t) cJSON_GetObjectItemCaseSensitive(sp, "bytes")->valuedouble);
	dm_fmt_size(
		u, sizeof u, (uint64_t) cJSON_GetObjectItemCaseSensitive(r2, "uploaded_bytes")->valuedouble
	);
	fprintf(
		f, "disk: %s free under ROOT, %s free on /; spool %s in %.0f files; reap_mode %s\n", a, b,
		c, cJSON_GetObjectItemCaseSensitive(sp, "files")->valuedouble,
		cJSON_GetObjectItemCaseSensitive(o, "reap_mode")->valuestring
	);
	fprintf(
		f, "r2: %.0f objects uploaded (%s), %.0f shards waiting, status: %s\n",
		cJSON_GetObjectItemCaseSensitive(r2, "uploaded_objects")->valuedouble, u,
		cJSON_GetObjectItemCaseSensitive(r2, "waiting_shards")->valuedouble,
		cJSON_GetObjectItemCaseSensitive(r2, "status")->valuestring
	);
	cJSON_Delete(o);
}

static int cmd_status(int argc, char** argv) {
	dm_db* db = open_db();
	if (!db) return 1;
	if (has_flag(argc, argv, "--json")) {
		cJSON* o = status_json(db);
		char* t = cJSON_Print(o);
		puts(t);
		free(t);
		cJSON_Delete(o);
	}
	else
		status_text(db, stdout);
	dm_db_close(db);
	return 0;
}

static volatile sig_atomic_t top_quit;

static void top_sigint(int sig) {
	(void) sig;
	top_quit = 1;
}

static int top_frame(dm_db* db, int every, char** out, size_t* len) {
	FILE* m = open_memstream(out, len);
	if (!m) return -1;
	status_text(db, m);
	time_t now = time(NULL);
	char ts[32];
	strftime(ts, sizeof ts, "%H:%M:%S", localtime(&now));
	fprintf(
		m, "\n%s, every %ds; j/k or arrows scroll, space/b page, g/G ends, q quits\n", ts, every
	);
	fclose(m);
	return 0;
}

// lines [off, off + rows) of the frame, each cleared to the end of the line, in one write
static void top_paint(const char* frame, int off, int rows, int cols) {
	dm_buf o = {0};
	dm_buf_put(&o, "\033[H", 3);
	const char* p = frame;
	for (int ln = 0; *p && ln < off + rows; ln++) {
		const char* e = strchr(p, '\n');
		size_t n = e ? (size_t) (e - p) : strlen(p);
		if (ln >= off) {
			dm_buf_put(&o, p, n < (size_t) cols ? n : (size_t) cols);
			dm_buf_put(&o, "\033[K", 3);
			// the tty's output processing turns this into \r\n
			if (ln + 1 < off + rows) dm_buf_put(&o, "\n", 1);
		}
		p = e ? e + 1 : p + n;
	}
	dm_buf_put(&o, "\033[J", 3);
	fwrite(o.p, 1, o.n, stdout);
	fflush(stdout);
	dm_buf_free(&o);
}

static int count_lines(const char* s) {
	int n = 0;
	for (; *s; s++) n += *s == '\n';
	return n;
}

// derived top [--every S] [--count N]: status redrawn in place on the alternate screen, cut to the
// window and scrollable; without a terminal it prints N frames (or until ctrl-c)
static int cmd_top(int argc, char** argv) {
	const char *ev = flag_val(argc, argv, "--every"), *cn = flag_val(argc, argv, "--count");
	int every = ev ? atoi(ev) : 1, count = cn ? atoi(cn) : 0;
	if (every < 0 || count < 0) {
		fprintf(stderr, "usage: top [--every S] [--count N]\n");
		return 1;
	}
	dm_db* db = open_db();
	if (!db) return 1;
	int tty = isatty(1) && isatty(0);
	top_quit = 0;
	struct sigaction sa, old;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = top_sigint;
	sigaction(SIGINT, &sa, &old);
	struct termios t0, t1;
	if (tty) {
		tcgetattr(0, &t0);
		t1 = t0;
		t1.c_lflag &= ~(tcflag_t) (ICANON | ECHO);
		t1.c_cc[VMIN] = 0, t1.c_cc[VTIME] = 0;
		tcsetattr(0, TCSANOW, &t1);
		fputs("\033[?1049h\033[?25l", stdout);
	}
	int off = 0;
	char* frame = NULL;
	size_t len = 0;
	for (int n = 0; !top_quit && (!count || n < count); n++) {
		free(frame);
		frame = NULL;
		if (top_frame(db, every, &frame, &len)) break;
		if (!tty) {
			fwrite(frame, 1, len, stdout);
			fflush(stdout);
			if (count && n + 1 == count) break;
		}
		// keys repaint at once; the data refreshes when the interval ends
		int64_t until = (int64_t) (dm_mono() * 1000) + (int64_t) every * 1000;
		int dirty = 1;
		do {
			if (tty && dirty) {
				struct winsize ws = {0};
				int rows = ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_row ? ws.ws_row : 24;
				int cols = ws.ws_col ? ws.ws_col : 80;
				int max = count_lines(frame) - rows;
				if (off > max) off = max;
				if (off < 0) off = 0;
				top_paint(frame, off, rows, cols);
				dirty = 0;
			}
			struct pollfd pf = {tty ? 0 : -1, POLLIN, 0};
			int64_t left = until - (int64_t) (dm_mono() * 1000);
			if (poll(&pf, 1, left > 0 ? (int) (left < 250 ? left : 250) : 0) > 0 &&
				(pf.revents & POLLIN)) {
				char k[8];
				ssize_t r = read(0, k, sizeof k);
				for (ssize_t q = 0; q < r; q++) {
					int arrow = q + 2 < r && k[q] == 27 && k[q + 1] == '[' ? k[q + 2] : 0;
					if (arrow) q += 2;
					if (k[q] == 'q')
						top_quit = 1;
					else if (k[q] == 'j' || arrow == 'B')
						off++;
					else if (k[q] == 'k' || arrow == 'A')
						off--;
					else if (k[q] == ' ' || arrow == '6')
						off += 10;
					else if (k[q] == 'b' || arrow == '5')
						off -= 10;
					else if (k[q] == 'g')
						off = 0;
					else if (k[q] == 'G')
						off = 1 << 20;
				}
				dirty = 1;
			}
			// repainting each turn picks up a window resize; a painted line is cleared, not the
			// screen
			dirty = 1;
		} while (!top_quit && (int64_t) (dm_mono() * 1000) < until);
	}
	free(frame);
	if (tty) {
		fputs("\033[?25h\033[?1049l", stdout);
		tcsetattr(0, TCSANOW, &t0);
	}
	fflush(stdout);
	sigaction(SIGINT, &old, NULL);
	dm_db_close(db);
	return 0;
}

static int cmd_progress(void) {
	dm_db* db = open_db();
	if (!db) return 1;
	const char* const* names;
	int n = dm_stage_names(&names);
	int64_t resolving = 0;
	for (int i = 0; i < n; i++) {
		srow s;
		collect_stage(db, names[i], &s);
		if (i == 0) resolving = s.c.pending + s.c.running;
		int64_t total = s.c.pending + s.c.running + s.c.done + s.c.failed + s.c.discarded;
		char ed[32];
		fmt_dur(ed, sizeof ed, s.eta);
		printf(
			"%-9s %lld / %lld done, %lld failed, %.1f per hour, eta %s%s%s\n", s.name,
			(long long) s.c.done, (long long) total, (long long) s.c.failed, s.rate, ed,
			i > 0 && resolving > 0 ? " (total growing)" : "",
			s.not_built ? " [not built yet]"
			: s.paused  ? " [paused]"
						: ""
		);
	}
	dm_db_close(db);
	return 0;
}

// #endregion

// #region logs and errors

static int cmd_tail(int argc, char** argv) {
	int n = argc > 1 ? atoi(argv[1]) : 40;
	dm_buf b = {0};
	if (dm_log_tail("engine", n > 0 ? n : 40, &b) != DM_OK) {
		fprintf(stderr, "no engine log yet\n");
		return 1;
	}
	fwrite(b.p, 1, b.n, stdout);
	dm_buf_free(&b);
	return 0;
}

static int err_cb(void* u, sqlite3_stmt* st) {
	(void) u;
	printf(
		"%6lld  %-9s %s\n", (long long) sqlite3_column_int64(st, 2), sqlite3_column_text(st, 0),
		sqlite3_column_text(st, 1) ? (const char*) sqlite3_column_text(st, 1) : "(no message)"
	);
	return 0;
}

static int cmd_errors(int argc, char** argv) {
	dm_db* db = open_db();
	if (!db) return 1;
	const char* stage = flag_val(argc, argv, "--stage");
	const char* lim = flag_val(argc, argv, "--limit");
	dm_db_each(
		db,
		"SELECT stage, e, n FROM ("
		" SELECT 'resolve' AS stage, substr(error,1,120) AS e, count(*) AS n FROM sources WHERE "
		"status='failed' GROUP BY e"
		" UNION ALL SELECT 'fetch', substr(error,1,120), count(*) FROM items WHERE status='failed' "
		"GROUP BY 2"
		" UNION ALL SELECT stage, substr(error,1,120), count(*) FROM jobs WHERE status='failed' "
		"GROUP BY 1, 2"
		" UNION ALL SELECT 'upload', substr(error,1,120), count(*) FROM shards WHERE "
		"status='failed' GROUP BY 2)"
		" WHERE (?1='' OR stage=?1) ORDER BY n DESC LIMIT ?2",
		"si", err_cb, NULL, stage ? stage : "", lim ? atoi(lim) : 25
	);
	dm_db_close(db);
	return 0;
}

// #endregion

// #region pause, stop and settings

static int cmd_pause(int argc, char** argv, int pause) {
	dm_db* db = open_db();
	if (!db) return 1;
	if (argc <= 1) {
		if (pause)
			dm_ctl_put(db, "pause:all", "1");
		else
			dm_db_run(db, "DELETE FROM control WHERE k LIKE 'pause:%'", "");
	}
	for (int i = 1; i < argc; i++) {
		if (!known_stage(argv[i])) {
			fprintf(stderr, "unknown stage %s\n", argv[i]);
			dm_db_close(db);
			return 1;
		}
		char k[64];
		snprintf(k, sizeof k, "pause:%s", argv[i]);
		if (pause)
			dm_ctl_put(db, k, "1");
		else
			dm_ctl_del(db, k);
	}
	printf("%s %s\n", pause ? "paused" : "resumed", argc <= 1 ? "all stages" : "the named stages");
	dm_db_close(db);
	return 0;
}

static int cmd_stop(int argc, char** argv) {
	dm_db* db = open_db();
	if (!db) return 1;
	int now = has_flag(argc, argv, "--now");
	if (!dm_daemon_alive(NULL)) {
		printf("daemon is not running\n");
		dm_db_close(db);
		return 0;
	}
	dm_ctl_put(db, "stop", now ? "2" : "1");
	int wait_s = now ? 30 : 1200;
	for (int i = 0; i < wait_s * 5; i++) {
		if (!dm_daemon_alive(NULL)) {
			printf("daemon stopped%s\n", now ? " (now; leases recover at the next start)" : "");
			dm_db_close(db);
			return 0;
		}
		struct timespec ts = {0, 200 * 1000 * 1000};
		nanosleep(&ts, NULL);
	}
	fprintf(stderr, "daemon still running after %d s; the stop flag stays set\n", wait_s);
	dm_db_close(db);
	return 1;
}

// graceful stop plus an exit code systemd restarts on; needs no sudo, and waits for the new pid
static int cmd_restart(int argc, char** argv) {
	(void) argc, (void) argv;
	dm_db* db = open_db();
	if (!db) return 1;
	int old = 0;
	if (!dm_daemon_alive(&old)) {
		printf("daemon is not running; start it with systemd\n");
		dm_db_close(db);
		return 1;
	}
	dm_ctl_put(db, "restart", "1");
	dm_ctl_put(db, "stop", "1");
	dm_db_close(db);
	printf("restart requested; waiting for the daemon to stop and systemd to start it again\n");
	for (int i = 0; i < 300 * 5; i++) {
		int pid = 0;
		if (dm_daemon_alive(&pid) && pid != old) {
			printf("daemon restarted (pid %d)\n", pid);
			return 0;
		}
		struct timespec ts = {0, 200 * 1000 * 1000};
		nanosleep(&ts, NULL);
	}
	fprintf(stderr, "no new daemon after 300 s; check `systemctl status derived-engine`\n");
	return 1;
}

static int cmd_set(int argc, char** argv) {
	dm_db* db = open_db();
	if (!db) return 1;
	int rc = 0;
	for (int i = 1; i < argc; i++) {
		char kv[512];
		snprintf(kv, sizeof kv, "%s", argv[i]);
		char* eq = strchr(kv, '=');
		dm_error e;
		if (!eq) {
			fprintf(stderr, "expected key=value, got %s\n", argv[i]);
			rc = 1;
			continue;
		}
		*eq = 0;
		if (dm_set_put(db, kv, eq + 1, &e)) {
			fprintf(stderr, "%s\n", e.msg);
			rc = 1;
		}
		else
			printf("%s = %s\n", kv, eq + 1);
	}
	dm_db_close(db);
	return rc;
}

static int cmd_get(int argc, char** argv) {
	dm_db* db = open_db();
	if (!db) return 1;
	size_t n;
	const dm_setting* s = dm_settings(&n);
	char v[300];
	int found = 0;
	for (size_t i = 0; i < n; i++) {
		if (argc > 1 && strcmp(argv[1], s[i].key) != 0) continue;
		dm_set_get(db, s[i].key, v, sizeof v);
		printf("%-18s %s%s\n", s[i].key, v, strcmp(v, s[i].def) ? "  (changed)" : "");
		found = 1;
	}
	dm_db_close(db);
	if (!found) fprintf(stderr, "unknown setting %s\n", argv[1]);
	return found ? 0 : 1;
}

// #endregion

// #region corpus and import

int dm_ctl_add_source(
	dm_db* db, const dm_source* src, int64_t max_bytes, const char* sha, int64_t run,
	const char* grp, int* added, int* changed, int* same
) {
	// a source's own max_bytes wins over the corpus default; the stored value feeds fetch and
	// extract
	max_bytes = dm_source_max_bytes(src, max_bytes);
	char* spec = dm_source_to_json(src, max_bytes);
	if (!spec) return DM_ENOMEM;
	char old[8192];
	if (dm_db_str(db, old, sizeof old, "SELECT spec FROM sources WHERE id=?", "s", src->id) == 0) {
		if (strcmp(old, spec) == 0)
			++*same;
		else {
			dm_db_run(
				db,
				"UPDATE sources SET spec=?, kind=?, domain=?, tier=?, expect=?, corpus_sha=?, "
				"max_bytes=?,"
				" status='pending', error=NULL, attempts=0, next_try=0, updated=? WHERE id=?",
				"sssilslls", spec, src->kind, src->domain, src->tier, src->expect, sha, max_bytes,
				dm_now(), src->id
			);
			++*changed;
		}
	}
	else {
		dm_db_run(
			db,
			"INSERT INTO sources(id, run, corpus_sha, kind, domain, tier, expect, spec, grp, "
			"max_bytes, updated)"
			" VALUES(?,?,?,?,?,?,?,?,?,?,?)",
			"slsssilssll", src->id, run, sha, src->kind, src->domain, src->tier, src->expect, spec,
			grp, max_bytes, dm_now()
		);
		++*added;
	}
	free(spec);
	return DM_OK;
}

static int cmd_corpus_add(const char* file) {
	dm_corpus* c = NULL;
	dm_error e;
	int rc = dm_corpus_parse(file, &c, &e);
	if (rc == DM_ENOTSUP) {
		fprintf(stderr, "corpus add: not built yet\n");
		return UNBUILT;
	}
	if (rc) {
		fprintf(stderr, "%s\n", e.msg);
		return 1;
	}
	dm_db* db = open_db();
	if (!db) {
		dm_corpus_free(c);
		return 1;
	}
	int64_t run = dm_ctl_i64(db, "run", 0);
	if (!run) {
		dm_db_run(db, "INSERT INTO runs(label, started) VALUES('default', ?)", "l", dm_now());
		run = dm_db_last_id(db);
		char b[24];
		snprintf(b, sizeof b, "%lld", (long long) run);
		dm_ctl_put(db, "run", b);
	}
	int added = 0, changed = 0, same = 0;
	dm_db_begin(db);
	for (size_t i = 0; i < c->nsources; i++)
		dm_ctl_add_source(
			db, &c->sources[i], c->max_bytes, c->sha256, run, "", &added, &changed, &same
		);
	dm_buf yaml = {0};
	if (dm_read_file(file, &yaml, 16u << 20, &e) == DM_OK)
		dm_db_run(
			db, "INSERT OR IGNORE INTO corpora(sha256, id, yaml, added) VALUES(?,?,?,?)", "ssbl",
			c->sha256, c->id, yaml.p, yaml.n, dm_now()
		);
	dm_db_commit(db);
	if (yaml.n) {
		char path[PATH_MAX], key[300];
		snprintf(
			path, sizeof path, "%s/out/corpus-%s-%.8s.yaml", dm_spool_root(), c->id, c->sha256
		);
		snprintf(
			key, sizeof key, "derived/v1/runs/%lld/corpus/%s.%.8s.yaml", (long long) run, c->id,
			c->sha256
		);
		if (dm_write_file(path, yaml.p, yaml.n, &e) == DM_OK &&
			dm_db_i64(db, 0, "SELECT count(*) FROM shards WHERE r2_key=?", "s", key) == 0)
			dm_shard_add_file(db, "corpus", (int) run, path, key, &e);
	}
	dm_buf_free(&yaml);
	printf(
		"corpus %s: %d new sources, %d changed, %d unchanged, %zu total\n", c->id, added, changed,
		same, c->nsources
	);
	dm_corpus_free(c);
	dm_db_close(db);
	return 0;
}

typedef struct {
	int64_t n;
} counter;

static int count_emit(void* u, const dm_item* it) {
	(void) it;
	((counter*) u)->n++;
	return 0;
}

static int cmd_corpus_check(const char* file) {
	dm_corpus* c = NULL;
	dm_error e;
	int rc = dm_corpus_parse(file, &c, &e);
	if (rc == DM_ENOTSUP) {
		fprintf(stderr, "corpus check: not built yet\n");
		return UNBUILT;
	}
	if (rc) {
		fprintf(stderr, "%s\n", e.msg);
		return 1;
	}
	char cache[PATH_MAX];
	snprintf(cache, sizeof cache, "%s/tmp/resolve-check", dm_spool_root());
	dm_mkdir_p(cache, NULL);
	int64_t items = 0, expect = 0;
	int bad = 0;
	for (size_t i = 0; i < c->nsources; i++) {
		counter k = {0};
		dm_error re;
		int r = dm_resolve_source(&c->sources[i], cache, count_emit, &k, &re);
		if (r) {
			printf(
				"%-28s %-14s expect %8lld  ERROR %s\n", c->sources[i].id, c->sources[i].kind,
				(long long) c->sources[i].expect, re.msg
			);
			bad++;
		}
		else
			printf(
				"%-28s %-14s expect %8lld  items %8lld\n", c->sources[i].id, c->sources[i].kind,
				(long long) c->sources[i].expect, (long long) k.n
			);
		items += k.n;
		expect += c->sources[i].expect;
	}
	printf(
		"total: %zu sources, %lld items, %lld expected binaries, %d sources failed to resolve\n",
		c->nsources, (long long) items, (long long) expect, bad
	);
	dm_corpus_free(c);
	return bad ? 1 : 0;
}

static int list_cb(void* u, sqlite3_stmt* st) {
	(void) u;
	printf(
		"%-28s %-14s %-12s tier %d  %-9s items %6lld / expect %6lld%s\n",
		sqlite3_column_text(st, 0), sqlite3_column_text(st, 1), sqlite3_column_text(st, 2),
		sqlite3_column_int(st, 3), sqlite3_column_text(st, 4),
		(long long) sqlite3_column_int64(st, 5), (long long) sqlite3_column_int64(st, 6),
		sqlite3_column_int(st, 7) ? "  DISABLED" : ""
	);
	return 0;
}

static int cmd_corpus(int argc, char** argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: corpus add|check <yaml> | list | disable <id>\n");
		return 1;
	}
	if (!strcmp(argv[1], "add") && argc > 2) return cmd_corpus_add(argv[2]);
	if (!strcmp(argv[1], "check") && argc > 2) return cmd_corpus_check(argv[2]);
	dm_db* db = open_db();
	if (!db) return 1;
	int rc = 0;
	if (!strcmp(argv[1], "list"))
		dm_db_each(
			db,
			"SELECT id, kind, domain, tier, status, resolved_items, expect, disabled FROM sources "
			"ORDER BY id",
			"", list_cb, NULL
		);
	else if (!strcmp(argv[1], "disable") && argc > 2) {
		dm_db_run(db, "UPDATE sources SET disabled=1 WHERE id=?", "s", argv[2]);
		int64_t n = dm_db_changes(db);
		dm_db_run(
			db, "UPDATE items SET status='discarded' WHERE source=? AND status='pending'", "s",
			argv[2]
		);
		printf(
			"%s: %s, %lld pending items discarded\n", argv[2], n ? "disabled" : "no such source",
			(long long) dm_db_changes(db)
		);
		rc = n ? 0 : 1;
	}
	else {
		fprintf(stderr, "usage: corpus add|check <yaml> | list | disable <id>\n");
		rc = 1;
	}
	dm_db_close(db);
	return rc;
}

static int cmd_import(int argc, char** argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: import <dir>\n");
		return 1;
	}
	char real[PATH_MAX];
	if (!realpath(argv[1], real)) {
		fprintf(stderr, "%s: %s\n", argv[1], strerror(errno));
		return 1;
	}
	char label[64];
	const char* base = strrchr(real, '/') ? strrchr(real, '/') + 1 : real;
	snprintf(label, sizeof label, "%s", base);
	for (char* p = label; *p; p++)
		if (!isalnum((unsigned char) *p) && *p != '.' && *p != '-' && *p != '_') *p = '_';
	char dest[PATH_MAX];
	snprintf(dest, sizeof dest, "%s/keep/import/%s", dm_root(), label);
	dm_error e;
	if (dm_mkdir_p(dest, &e)) {
		fprintf(stderr, "%s\n", e.msg);
		return 1;
	}
	DIR* d = opendir(real);
	if (!d) return 1;
	struct dirent* de;
	int n = 0, skipped = 0;
	while ((de = readdir(d)) != NULL) {
		size_t l = strlen(de->d_name);
		if (l < 6 || strcmp(de->d_name + l - 5, ".wasm") != 0 || strchr(de->d_name, '/')) continue;
		char from[PATH_MAX], to[PATH_MAX];
		struct stat st;
		snprintf(from, sizeof from, "%s/%s", real, de->d_name);
		if (lstat(from, &st) != 0 || !S_ISREG(st.st_mode)) continue;
		dm_buf b = {0};
		if (dm_read_file(from, &b, 512u << 20, &e) != DM_OK || b.n < 8 ||
			memcmp(b.p, "\0asm\1\0\0\0", 8) != 0) {
			skipped++;
			dm_buf_free(&b);
			continue;
		}
		snprintf(to, sizeof to, "%s/%s", dest, de->d_name);
		if (dm_write_file(to, b.p, b.n, &e) == DM_OK) n++;
		dm_buf_free(&b);
	}
	closedir(d);
	dm_db* db = open_db();
	if (!db) return 1;
	dm_source src;
	memset(&src, 0, sizeof src);
	snprintf(src.id, sizeof src.id, "import-%s", label);
	snprintf(src.kind, sizeof src.kind, "local");
	snprintf(src.domain, sizeof src.domain, "mixed");
	src.tier = 1;
	src.expect = n;
	dm_kv kv = {"path", dest};
	src.kv = &kv;
	src.nkv = 1;
	int added = 0, changed = 0, same = 0;
	dm_ctl_add_source(
		db, &src, 536870912, "", dm_ctl_i64(db, "run", 0), "validation", &added, &changed, &same
	);
	printf(
		"imported %d wasm files into %s as source %s (validation group; %d skipped as not wasm)\n",
		n, dest, src.id, skipped
	);
	dm_db_close(db);
	return 0;
}

// #endregion

// #region retry, discard, reprocess

typedef struct {
	const char *stage, *source, *sha, *error;
	int64_t ref; // 0: any
} filt;

// binaries of a source, and snapshots of those binaries
#define BIN_OF_SRC                                                                                 \
	"(SELECT b.id FROM binaries b JOIN items i ON i.id=b.first_item WHERE i.source=?1)"

// the daemon can hold the write lock past the 5 s busy timeout (startup recovery, a long commit),
// and a failed write used to print "0 rows"; take the lock first and fail loudly instead
static int write_begin(dm_db* db) {
	for (int i = 0; i < 6; i++)
		if (dm_db_begin(db) == DM_OK) return 0;
	fprintf(
		stderr, "db busy: the daemon held the write lock for 30 s; nothing changed, run it again\n"
	);
	return 1;
}

static int write_end(dm_db* db, int bad) {
	if (!bad && dm_db_commit(db) == DM_OK) return 0;
	dm_db_rollback(db);
	fprintf(stderr, "db write failed; nothing changed\n");
	return 1;
}

// -1 when any statement failed
static int64_t requeue(dm_db* db, const char* from_list, const char* to, int reset, const filt* f) {
	int64_t total = 0;
	int bad = 0;
	char sql[1800], set[200];
	snprintf(
		set, sizeof set, "status='%s'%s", to,
		reset ? ", attempts=0, next_try=0, error=NULL, lease_owner=NULL" : ""
	);
	const char* src = f->source ? f->source : "";
	const char* err = f->error ? f->error : "";
	char like[300];
	snprintf(like, sizeof like, "%%%s%%", err);
	char sha_bin[120];
	snprintf(sha_bin, sizeof sha_bin, "(SELECT id FROM binaries WHERE sha256=?3)");
	int all = !f->stage;
	if (all || !strcmp(f->stage, "resolve")) {
		if (!f->sha) {
			snprintf(
				sql, sizeof sql,
				"UPDATE sources SET %s WHERE status IN (%s) AND (?1='' OR id=?1) AND (?2='' OR "
				"error LIKE ?4)",
				set, from_list
			);
			bad |= dm_db_run(db, sql, "ssss", src, err, "", like) != DM_OK;
			total += dm_db_changes(db);
		}
	}
	if (all || !strcmp(f->stage, "fetch")) {
		if (!f->sha) {
			snprintf(
				sql, sizeof sql,
				"UPDATE items SET %s WHERE status IN (%s) AND (?1='' OR source=?1) AND (?2='' OR "
				"error LIKE ?4)",
				set, from_list
			);
			bad |= dm_db_run(db, sql, "ssss", src, err, "", like) != DM_OK;
			total += dm_db_changes(db);
		}
	}
	snprintf(
		sql, sizeof sql,
		"UPDATE jobs SET %s WHERE status IN (%s) AND (?5='' OR stage=?5) AND (?2='' OR error LIKE "
		"?4) AND"
		" (?1='' OR (stage='extract' AND ref IN (SELECT id FROM items WHERE source=?1)) OR"
		"  (stage IN ('static','store','codegen','dyn','profile') AND ref IN " BIN_OF_SRC ") OR"
		"  (stage IN ('price','snappack','m13') AND ref IN (SELECT id FROM snapshots WHERE binary "
		"IN " BIN_OF_SRC "))) AND"
		" (?3='' OR (stage IN ('static','store','codegen','dyn','profile') AND ref IN "
		"(SELECT id FROM binaries WHERE sha256=?3)"
		") OR"
		"  (stage IN ('price','snappack','m13') AND ref IN (SELECT id FROM snapshots WHERE binary "
		"IN (SELECT id FROM binaries WHERE sha256=?3))))"
		" AND (?6=0 OR ref=?6)",
		set, from_list
	);
	bad |= dm_db_run(
			   db, sql, "sssssl", src, err, f->sha ? f->sha : "", like, f->stage ? f->stage : "",
			   f->ref
		   ) != DM_OK;
	total += dm_db_changes(db);
	(void) sha_bin;
	return bad ? -1 : total;
}

static int parse_filt(int argc, char** argv, filt* f) {
	f->stage = flag_val(argc, argv, "--stage");
	f->source = flag_val(argc, argv, "--source");
	f->sha = flag_val(argc, argv, "--sha");
	f->error = flag_val(argc, argv, "--error");
	const char* ref = flag_val(argc, argv, "--ref");
	f->ref = ref ? atoll(ref) : 0;
	// sources, items and shards have no ref column, so the filter would not reach them
	if (ref && (f->ref <= 0 || !f->stage || strcmp(dm_stage_table(f->stage), "jobs"))) {
		fprintf(stderr, "--ref needs a positive job ref and a --stage whose rows are jobs\n");
		return 1;
	}
	if (f->stage && !known_stage(f->stage)) {
		fprintf(stderr, "unknown stage %s\n", f->stage);
		return 1;
	}
	return 0;
}

static int cmd_retry(int argc, char** argv) {
	filt f;
	if (parse_filt(argc, argv, &f)) return 1;
	dm_db* db = open_db();
	if (!db) return 1;
	if (write_begin(db)) {
		dm_db_close(db);
		return 1;
	}
	int64_t n = requeue(db, "'failed'", "pending", 1, &f);
	int bad = n < 0;
	if (!bad && (!f.stage || !strcmp(f.stage, "upload"))) {
		bad = dm_db_run(
				  db,
				  "UPDATE shards SET status='sealed', attempts=0, next_try=0, error=NULL WHERE "
				  "status='failed'",
				  ""
			  ) != DM_OK;
		n += dm_db_changes(db);
	}
	if (write_end(db, bad)) {
		dm_db_close(db);
		return 1;
	}
	printf("%lld rows back to pending\n", (long long) n);
	dm_db_close(db);
	return 0;
}

// derived alloc backfill [--per-family N]: allocator records for snapshots priced before price
// wrote them
static int cmd_alloc(int argc, char** argv) {
	if (argc < 2 || strcmp(argv[1], "backfill")) {
		fprintf(
			stderr,
			"usage: derived alloc backfill [--per-family N] (0 = every snapshot; default 3)\n"
		);
		return 1;
	}
	const char* pf = flag_val(argc, argv, "--per-family");
	int per = pf ? atoi(pf) : 3;
	dm_db* db = open_db();
	if (!db) return 1;
	if (write_begin(db)) {
		dm_db_close(db);
		return 1;
	}
	int n = dm_alloc_backfill(db, per);
	if (write_end(db, n < 0)) {
		dm_db_close(db);
		return 1;
	}
	printf("%d alloc jobs enqueued\n", n);
	dm_db_close(db);
	return n < 0;
}

static int cmd_discard(int argc, char** argv) {
	filt f;
	if (parse_filt(argc, argv, &f)) return 1;
	if (!f.source && !f.sha && !f.stage) {
		fprintf(stderr, "discard needs --source, --sha or --stage\n");
		return 1;
	}
	dm_db* db = open_db();
	if (!db) return 1;
	if (write_begin(db)) {
		dm_db_close(db);
		return 1;
	}
	int64_t n = requeue(db, "'pending','failed'", "discarded", 0, &f);
	if (write_end(db, n < 0)) {
		dm_db_close(db);
		return 1;
	}
	printf("%lld rows marked discarded; no data was deleted\n", (long long) n);
	dm_db_close(db);
	return 0;
}

static int cmd_reprocess(int argc, char** argv) {
	filt f;
	if (parse_filt(argc, argv, &f)) return 1;
	if (!f.stage) {
		fprintf(stderr, "reprocess needs --stage\n");
		return 1;
	}
	dm_db* db = open_db();
	if (!db) return 1;
	if (write_begin(db)) {
		dm_db_close(db);
		return 1;
	}
	int64_t n = requeue(db, "'done','failed','discarded'", "pending", 1, &f);
	int bad = n < 0;
	int64_t cleared = 0;
	// dyn skips inputs that already have a row; drop the rows with no snapshot so they run again
	// (rows with snapshots stay, since priced rows hang off them)
	if (!bad && !strcmp(f.stage, "dyn")) {
		bad = dm_db_run(
				  db,
				  "DELETE FROM runs_dyn WHERE nsnaps=0 AND binary IN"
				  " (SELECT ref FROM jobs WHERE stage='dyn' AND status='pending')",
				  ""
			  ) != DM_OK;
		cleared = dm_db_changes(db);
	}
	if (write_end(db, bad)) {
		dm_db_close(db);
		return 1;
	}
	if (!strcmp(f.stage, "dyn"))
		printf("%lld dyn runs without a snapshot cleared\n", (long long) cleared);
	printf(
		"%lld rows requeued for %s (binaries missing from the spool are fetched back from their R2 "
		"pack)\n",
		(long long) n, f.stage
	);
	dm_db_close(db);
	return 0;
}

// #endregion

// #region archive, new-run, reap, r2

static int text_cb(void* u, sqlite3_stmt* st) {
	const char* t = (const char*) sqlite3_column_text(st, 0);
	*(char**) u = t ? strdup(t) : NULL;
	return 1;
}

typedef struct {
	char (*tc)[2][128];
	int n, cap;
} col_list;

static int col_cb(void* u, sqlite3_stmt* st) {
	col_list* l = u;
	if (l->n == l->cap) {
		int cap = l->cap ? l->cap * 2 : 64;
		void* t = realloc(l->tc, (size_t) cap * sizeof *l->tc);
		if (!t) return 1;
		l->tc = t, l->cap = cap;
	}
	snprintf(l->tc[l->n][0], 128, "%s", (const char*) sqlite3_column_text(st, 0));
	snprintf(l->tc[l->n][1], 128, "%s", (const char*) sqlite3_column_text(st, 1));
	l->n++;
	return 0;
}

// the archive copy is published, so the host's root path becomes $DERIVED_ROOT in every text value;
// returns the rows changed, or -1
static int64_t scrub_root(const char* path, const char* root) {
	dm_db* c = NULL;
	dm_error e;
	if (!root || !*root || dm_db_open(path, &c, &e)) return -1;
	col_list l = {0};
	int rc = dm_db_each(
		c,
		"SELECT m.name, p.name FROM sqlite_master m JOIN pragma_table_info(m.name) p"
		" WHERE m.type='table' AND m.name NOT LIKE 'sqlite_%'",
		"", col_cb, &l
	);
	int64_t changed = 0;
	for (int i = 0; !rc && i < l.n; i++) {
		char sql[600];
		snprintf(
			sql, sizeof sql,
			"UPDATE \"%s\" SET \"%s\"=replace(\"%s\", ?, '$DERIVED_ROOT')"
			" WHERE typeof(\"%s\")='text' AND instr(\"%s\", ?) > 0",
			l.tc[i][0], l.tc[i][1], l.tc[i][1], l.tc[i][1], l.tc[i][1]
		);
		rc = dm_db_run(c, sql, "ss", root, root);
		changed += dm_db_changes(c);
	}
	free(l.tc);
	dm_db_close(c);
	return rc ? -1 : changed;
}

static int cmd_archive(int argc, char** argv) {
	dm_db* db = open_db();
	if (!db) return 1;
	const char* label = flag_val(argc, argv, "--label");
	int64_t run = dm_ctl_i64(db, "run", 0);
	if (label) dm_db_run(db, "UPDATE runs SET label=? WHERE id=?", "sl", label, run);
	char ts[20];
	dm_utc(ts, dm_now());
	char dir[PATH_MAX], p[PATH_MAX], key[400];
	snprintf(dir, sizeof dir, "%s/reports/%s", dm_root(), ts);
	dm_error e;
	if (dm_mkdir_p(dir, &e)) {
		fprintf(stderr, "%s\n", e.msg);
		return 1;
	}
	dm_buf b = {0};
	cJSON* st = status_json(db);
	char* sj = cJSON_Print(st);
	cJSON_Delete(st);
	snprintf(p, sizeof p, "%s/status.json", dir);
	dm_write_file(p, sj, strlen(sj), NULL);
	free(sj);
	dm_report_build(db, 1, 0, &b);
	snprintf(p, sizeof p, "%s/interim.md", dir);
	dm_write_file(p, b.p, b.n, NULL);
	dm_buf_free(&b);
	char* aj = NULL;
	dm_db_each(db, "SELECT json FROM analysis_runs ORDER BY id DESC LIMIT 1", "", text_cb, &aj);
	snprintf(p, sizeof p, "%s/analysis.json", dir);
	dm_write_file(p, aj ? aj : "{}", aj ? strlen(aj) : 2, NULL);
	free(aj);
	snprintf(p, sizeof p, "%s/engine.db", dir);
	char sql[PATH_MAX + 40];
	snprintf(sql, sizeof sql, "VACUUM INTO '%s'", p);
	dm_db_run(db, sql, "");
	int64_t scrubbed = scrub_root(p, dm_root());
	if (scrubbed < 0) {
		fprintf(stderr, "archive: cannot scrub the root path from %s; nothing queued\n", p);
		dm_db_close(db);
		return 1;
	}

	static const char* const files[] = {"status.json", "interim.md", "analysis.json", NULL};
	for (int i = 0; files[i]; i++) {
		char src[PATH_MAX], dst[PATH_MAX];
		snprintf(src, sizeof src, "%s/%s", dir, files[i]);
		snprintf(
			dst, sizeof dst, "%s/out/report-%lld-%s-%s", dm_spool_root(), (long long) run, ts,
			files[i]
		);
		dm_buf f = {0};
		if (dm_read_file(src, &f, 64u << 20, &e) == DM_OK &&
			dm_write_file(dst, f.p, f.n, &e) == DM_OK) {
			snprintf(
				key, sizeof key, "derived/v1/runs/%lld/reports/%s/%s", (long long) run, ts, files[i]
			);
			dm_shard_add_file(db, "report", (int) run, dst, key, &e);
		}
		dm_buf_free(&f);
	}
	dm_buf raw = {0};
	if (dm_read_file(p, &raw, 4096ull << 20, &e) == DM_OK) {
		size_t bound = ZSTD_compressBound(raw.n);
		uint8_t* z = malloc(bound);
		size_t c = z ? ZSTD_compress(z, bound, raw.p, raw.n, 10) : 0;
		if (z && !ZSTD_isError(c)) {
			char dst[PATH_MAX];
			snprintf(
				dst, sizeof dst, "%s/out/state-%lld-%s.db.zst", dm_spool_root(), (long long) run, ts
			);
			if (dm_write_file(dst, z, c, &e) == DM_OK) {
				snprintf(
					key, sizeof key, "derived/v1/runs/%lld/state/engine-%s.db.zst", (long long) run,
					ts
				);
				dm_shard_add_file(db, "state", (int) run, dst, key, &e);
			}
		}
		free(z);
	}
	dm_buf_free(&raw);
	char k[48], v[200];
	snprintf(k, sizeof k, "archive:%lld", (long long) run);
	snprintf(v, sizeof v, "%s", label ? label : ts);
	dm_ctl_put(db, k, v);
	printf(
		"archive of run %lld queued: reports and a db copy are in %s; the daemon seals every open "
		"shard,\n"
		"uploads them, and marks the run archived once all of its shards are uploaded%s\n",
		(long long) run, dir,
		dm_daemon_alive(NULL) ? "" : " (the daemon is not running: start it to upload)"
	);
	dm_db_close(db);
	return 0;
}

static int cmd_new_run(int argc, char** argv) {
	const char* label = flag_val(argc, argv, "--label");
	if (!label) {
		fprintf(stderr, "usage: new-run --label L [--corpus file]\n");
		return 1;
	}
	dm_db* db = open_db();
	if (!db) return 1;
	dm_db_run(db, "INSERT INTO runs(label, started) VALUES(?,?)", "sl", label, dm_now());
	int64_t id = dm_db_last_id(db);
	char b[24];
	snprintf(b, sizeof b, "%lld", (long long) id);
	dm_ctl_put(db, "run", b);
	dm_db_close(db);
	printf(
		"run %lld (%s) started; the binary store is shared with earlier runs\n", (long long) id,
		label
	);
	const char* corpus = flag_val(argc, argv, "--corpus");
	return corpus ? cmd_corpus_add(corpus) : 0;
}

static int cmd_reap(int argc, char** argv) {
	dm_db* db = open_db();
	if (!db) return 1;
	int dry = has_flag(argc, argv, "--dry-run");
	dm_reap_stats st;
	dm_error e;
	int rc = dm_reap_pass(db, dry, &st, &e);
	if (rc) {
		fprintf(stderr, "%s\n", e.msg);
		dm_db_close(db);
		return 1;
	}
	char mode[16];
	dm_set_get(db, "reap_mode", mode, sizeof mode);
	printf(
		"reap_mode %s%s: %d considered, %d unlinked, %d would unlink, %d refused, %lld bytes "
		"freed\n"
		"directories: %d removed, %d would remove, %d not empty\nplan: %s\n",
		mode, dry ? " (dry run)" : "", st.considered, st.unlinked, st.would, st.refused,
		(long long) st.bytes, st.dirs_removed, st.dirs_would, st.dirs_kept, st.plan
	);
	if (dry) {
		FILE* f = fopen(st.plan, "r");
		char line[1200];
		for (int i = 0; f && i < 60 && fgets(line, sizeof line, f); i++) fputs(line, stdout);
		if (f) fclose(f);
	}
	dm_db_close(db);
	return 0;
}

// snapshots written while BEGIN or INSERT lost the lock (run 1, 2026-11-25) name parents that never
// existed, which blocks their price chains. Each gets what dyn would have written: the previous
// fuel snapshot in the same run directory, else the binary's instantiate image (growth rungs: the
// image)
#define REPAIR_WHERE                                                                               \
	"ladder IN (0,1,2) AND parent IS NOT NULL AND parent<>0 AND NOT EXISTS"                        \
	" (SELECT 1 FROM snapshots x WHERE x.id=snapshots.parent)"
#define REPAIR_INIT                                                                                \
	"COALESCE((SELECT i.id FROM snapshots i WHERE i.binary=snapshots.binary AND i.ladder=4), 0)"
#define REPAIR_PARENT                                                                              \
	"CASE WHEN ladder=1 THEN " REPAIR_INIT " ELSE COALESCE((SELECT p.id FROM snapshots p"          \
	" WHERE p.binary=snapshots.binary AND p.ladder=0 AND p.id<snapshots.id AND rtrim(p.path,"      \
	" replace(p.path,'/',''))=rtrim(snapshots.path, replace(snapshots.path,'/','')) ORDER BY "     \
	"p.id DESC LIMIT 1),"                                                                          \
	" " REPAIR_INIT ") END"

static int repair_cb(void* u, sqlite3_stmt* st) {
	(void) u;
	printf(
		"snapshot %lld (binary %lld, ladder %d): parent %lld -> %lld\n",
		(long long) sqlite3_column_int64(st, 0), (long long) sqlite3_column_int64(st, 1),
		sqlite3_column_int(st, 2), (long long) sqlite3_column_int64(st, 3),
		(long long) sqlite3_column_int64(st, 4)
	);
	return 0;
}

static int cmd_repair_parents(int argc, char** argv) {
	int go = has_flag(argc, argv, "--go");
	dm_db* db = open_db();
	if (!db) return 1;
	dm_db_each(
		db,
		"SELECT id, binary, ladder, parent, " REPAIR_PARENT " FROM snapshots WHERE " REPAIR_WHERE
		" ORDER BY id",
		"", repair_cb, NULL
	);
	int64_t n = dm_db_i64(db, 0, "SELECT count(*) FROM snapshots WHERE " REPAIR_WHERE, "");
	int64_t on = dm_db_i64(
		db, 0,
		"SELECT count(*) FROM jobs WHERE stage IN ('price','snappack','m13') AND status IN"
		" ('pending','failed') AND NOT EXISTS (SELECT 1 FROM snapshots s WHERE s.id=jobs.ref)",
		""
	);
	if (!go) {
		printf(
			"%lld snapshots with a missing parent, %lld orphan price or snappack jobs; dry run, "
			"--go to"
			" repair\n",
			(long long) n, (long long) on
		);
		dm_db_close(db);
		return 0;
	}
	if (write_begin(db)) {
		dm_db_close(db);
		return 1;
	}
	int bad =
		dm_db_run(db, "UPDATE snapshots SET parent=" REPAIR_PARENT " WHERE " REPAIR_WHERE, "") !=
		DM_OK;
	int64_t done = dm_db_changes(db);
	// price and snappack jobs queued for snapshot ids that never existed can never be claimed
	bad = bad || dm_db_run(
					 db,
					 "UPDATE jobs SET status='discarded', error='snapshot never existed' WHERE"
					 " stage IN ('price','snappack','m13') AND status IN ('pending','failed') AND"
					 " NOT EXISTS (SELECT 1 FROM snapshots s WHERE s.id=jobs.ref)",
					 ""
				 ) != DM_OK;
	int64_t orphans = dm_db_changes(db);
	if (write_end(db, bad)) {
		dm_db_close(db);
		return 1;
	}
	printf(
		"%lld snapshots relinked, %lld orphan price or snappack jobs discarded\n", (long long) done,
		(long long) orphans
	);
	dm_db_close(db);
	return 0;
}

// night: show the profile; skip keeps the day profile until the open or next window ends; resume
// undoes a skip; on and off switch the schedule
static int cmd_night(int argc, char** argv) {
	dm_db* db = open_db();
	if (!db) return 1;
	dm_tz_init(db);
	const char* a = argc > 1 ? argv[1] : "status";
	int rc = 0;
	dm_error e;
	if (!strcmp(a, "skip")) {
		char b[24];
		snprintf(b, sizeof b, "%lld", (long long) dm_night_window_end(db, dm_now()));
		rc = dm_ctl_put(db, "night_skip_until", b) ? 1 : 0;
	}
	else if (!strcmp(a, "resume")) {
		dm_ctl_del(db, "night_skip_until");
	}
	else if (!strcmp(a, "on") || !strcmp(a, "off")) {
		rc = dm_set_put(db, "night", a, &e) ? 1 : 0;
		if (rc) fprintf(stderr, "%s\n", e.msg);
	}
	else if (strcmp(a, "status") != 0) {
		fprintf(stderr, "usage: night [status|skip|resume|on|off]\n");
		dm_db_close(db);
		return 1;
	}
	if (rc) fprintf(stderr, "db write failed; nothing changed\n");
	cJSON* o = status_json(db);
	print_profile(stdout, cJSON_GetObjectItemCaseSensitive(o, "profile"));
	cJSON_Delete(o);
	dm_db_close(db);
	return rc;
}

static int cmd_requalify(void) {
	dm_db* db = open_db();
	if (!db) return 1;
	int64_t runs = 0, bins = 0;
	dm_error e;
	if (dm_q_requalify(db, &runs, &bins, &e)) {
		fprintf(stderr, "%s\n", e.msg);
		dm_db_close(db);
		return 1;
	}
	dm_qcfg qc;
	dm_qcfg_load(db, &qc);
	printf(
		"requalified %lld runs and %lld binaries (q2_fuel %llu, q3_fuel %llu, q2_pages %u, "
		"q3_pages %u)\n",
		(long long) runs, (long long) bins, (unsigned long long) qc.q2_fuel,
		(unsigned long long) qc.q3_fuel, qc.q2_pages, qc.q3_pages
	);
	for (int q = 0; q <= 5; q++)
		printf(
			"Q%d: %lld binaries\n", q,
			(long long)
				dm_db_i64(db, 0, "SELECT count(*) FROM binaries WHERE COALESCE(q,0)=?", "i", q)
		);
	dm_db_close(db);
	return 0;
}

static int cmd_checkpoint(int argc, char** argv) {
	dm_db* db = open_db();
	if (!db) return 1;
	int run = (int) dm_ctl_i64(db, "run", dm_db_i64(db, 1, "SELECT max(id) FROM runs", ""));
	int64_t up = dm_uptime_get(db, run);
	const char* h = flag_val(argc, argv, "--hours");
	int hours = h ? atoi(h) : (int) (up / 3600);
	if (h && (hours < 0 || strspn(h, "0123456789") != strlen(h))) {
		fprintf(stderr, "--hours takes a whole number of hours\n");
		dm_db_close(db);
		return 1;
	}
	dm_error e;
	int rc = dm_checkpoint_write(db, run, hours, up, &e);
	if (rc)
		fprintf(stderr, "%s\n", e.msg);
	else
		printf(
			"checkpoint %dh written to reports/checkpoint-%dh.json; catalog and selector frozen in "
			"keep/catalog/%dh/ "
			"and queued for R2\n",
			hours, hours, hours
		);
	dm_db_close(db);
	return rc ? 1 : 0;
}

static int cmd_r2(int argc, char** argv) {
	if (argc < 2 || strcmp(argv[1], "check")) {
		fprintf(stderr, "usage: r2 check\n");
		return 1;
	}
	dm_r2 r2;
	dm_error e;
	int rc = dm_r2_init(&r2, &e);
	if (rc == DM_ENOTSUP) {
		fprintf(stderr, "r2 check: not built yet\n");
		return UNBUILT;
	}
	if (rc) {
		fprintf(stderr, "credentials: %s\n", e.msg);
		return 1;
	}
	printf("credentials present (values not shown)\n");
	dm_db* db = open_db();
	if (!db) return 1;
	char ts[20], path[PATH_MAX], key[200], md5[33], etag[65];
	dm_utc(ts, dm_now());
	snprintf(path, sizeof path, "%s/tmp/r2probe-%s.txt", dm_spool_root(), ts);
	snprintf(key, sizeof key, "%s_probe/%s.txt", r2.prefix, ts);
	rc = dm_write_file(path, "derived probe\n", 14, &e);
	if (rc == DM_OK) rc = dm_spool_register(db, path, "probe", 0, &e);
	if (rc == DM_OK) rc = dm_r2_put_verified(&r2, key, path, "kind=probe\n", md5, &e);
	int64_t size = 0;
	if (rc == DM_OK) rc = dm_r2_head(&r2, key, &size, etag, &e);
	if (rc == DM_OK) dm_spool_mark_uploaded(db, path, key, md5, &e);
	if (rc)
		fprintf(stderr, "probe failed: %s\n", e.msg);
	else
		printf("probe object %s put and verified (%lld bytes)\n", key, (long long) size);
	dm_db_close(db);
	return rc ? 1 : 0;
}

// #endregion

// #region selftest

static int st_fail;

static void check(const char* name, int ok) {
	printf("%s %s\n", ok ? "PASS" : "FAIL", name);
	if (!ok) st_fail++;
}

static void skip(const char* name, const char* why) {
	printf("SKIP %s (%s)\n", name, why);
}

static int cmd_selftest(void) {
	char h[65], m[33];
	dm_sha256_hex("abc", 3, h);
	check(
		"sha256 of abc",
		strcmp(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0
	);
	dm_md5_hex("abc", 3, m);
	check("md5 of abc", strcmp(m, "900150983cd24fb0d6963f7d28e17f72") == 0);
	check(
		"parse size 4M and 60G",
		dm_parse_size("4M") == 4194304 && dm_parse_size("60G") == 64424509440LL
	);
	dm_mem mem;
	dm_mem_init(&mem, 1 << 20);
	uint8_t* pg = dm_mem_page_rw(&mem, 3);
	if (pg) pg[7] = 9;
	check(
		"dm_mem sparse pages", pg && dm_mem_page(&mem, 3)[7] == 9 && dm_mem_page(&mem, 4) == NULL
	);
	dm_mem_free(&mem);
	dm_buf out = {0};
	char* argv[] = {"echo", "selftest", NULL};
	dm_run_opts o = {.argv = argv, .out = &out, .timeout_ms = 5000};
	int status = -1;
	check("run_argv echo", dm_run_argv(&o, &status, NULL) == DM_OK && status == 0 && out.n == 9);
	dm_buf_free(&out);

	dm_db* db = NULL;
	dm_error e;
	if (dm_db_open(":memory:", &db, &e) == DM_OK) {
		char home_x[PATH_MAX], spool_up[PATH_MAX];
		const char* home = getenv("HOME");
		snprintf(home_x, sizeof home_x, "%s/x", home ? home : "/root");
		snprintf(spool_up, sizeof spool_up, "%s/../x", dm_spool_root());
		const char* bad[] = {"/", home_x, "relative/x", "/tmp/x", spool_up, "/tmp/*", NULL};
		int ok = 1;
		for (int i = 0; bad[i]; i++) ok &= dm_safe_unlink(db, bad[i], &e) == DM_EREFUSE;
		check("safe_unlink refuses protected and out-of-spool paths", ok);
		dm_db_close(db);
	}
	else
		check("open in-memory db", 0);

	char exe[PATH_MAX], fx[PATH_MAX];
	ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
	if (n > 0) {
		exe[n] = 0;
		char* s = strrchr(exe, '/');
		if (s) *s = 0;
		snprintf(fx, sizeof fx, "%s/../tests/fixtures/tinyimg.wasm", exe);
		dm_buf w = {0};
		if (dm_read_file(fx, &w, 0, NULL) == DM_OK) {
			dm_static* st = NULL;
			int rc = dm_static_analyze(w.p, w.n, &st, &e);
			if (rc == DM_ENOTSUP)
				skip("static parser on tinyimg fixture", "wasm not built");
			else
				check("static parser on tinyimg fixture", rc == DM_OK);
			if (st) dm_static_free(st);
		}
		else
			skip("static parser on tinyimg fixture", "fixture not found next to the binary");
		dm_buf_free(&w);
	}
	uint8_t page[DM_PAGE] = {0}, back[DM_PAGE];
	dm_codec_ctx cc = {0};
	dm_buf enc = {0};
	int rc = dm_codec_encode(DM_P_RAW, page, &cc, &enc);
	if (rc == DM_ENOTSUP)
		skip("coder round trip", "price not built");
	else
		check(
			"coder round trip", rc >= 0 &&
									dm_codec_decode(DM_P_RAW, enc.p, enc.n, &cc, back) >= 0 &&
									memcmp(page, back, DM_PAGE) == 0
		);
	dm_buf_free(&enc);
	skip("CPU and GPU score parity", "discovery not built");
	printf("%s\n", st_fail ? "selftest FAILED" : "selftest passed");
	return st_fail ? 1 : 0;
}

// #endregion

// #region dispatch

#ifdef DM_TEST
static int cmd_testjob(int argc, char** argv) {
	dm_db* db = open_db();
	if (!db || argc < 3) return 1;
	for (int i = 0; i < atoi(argv[2]); i++)
		dm_job_enqueue(db, "testsleep", 1000 * (i + 1) + atoi(argc > 3 ? argv[3] : "2"));
	dm_db_close(db);
	return 0;
}
#endif

// #region m13

// m13 profile: enqueue access-profile jobs for binaries with a dyn run at quality q or more, at
// most K per family (highest quality first); dry run unless --go
static int m13_profile(int argc, char** argv) {
	const char *qs = flag_val(argc, argv, "--q"), *ks = flag_val(argc, argv, "--per-family");
	int q = qs ? atoi(qs) : 3, k = ks ? atoi(ks) : 1, go = has_flag(argc, argv, "--go");
	if (k < 1) k = 1;
	dm_db* db = open_db();
	if (!db) return 1;
	const char* pick =
		"SELECT id FROM (SELECT b.id, ROW_NUMBER() OVER (PARTITION BY b.family ORDER BY"
		" COALESCE(b.q,0) DESC, b.id) AS rk FROM binaries b WHERE COALESCE(b.q,0)>=? AND "
		"b.domain<>'synthetic'"
		" AND EXISTS (SELECT 1 FROM runs_dyn r WHERE r.binary=b.id)) WHERE rk<=?"
		" AND id NOT IN (SELECT ref FROM jobs WHERE stage='profile')";
	char sql[900];
	snprintf(sql, sizeof sql, "SELECT count(*) FROM (%s)", pick);
	int64_t n = dm_db_i64(db, -1, sql, "ii", q, k);
	if (n < 0) {
		fprintf(stderr, "m13 profile: cannot select binaries\n");
		dm_db_close(db);
		return 1;
	}
	if (!go) {
		printf(
			"%lld binaries to profile (q >= %d, at most %d per family); add --go to enqueue them\n",
			(long long) n, q, k
		);
		dm_db_close(db);
		return 0;
	}
	if (write_begin(db)) {
		dm_db_close(db);
		return 1;
	}
	snprintf(
		sql, sizeof sql,
		"INSERT OR IGNORE INTO jobs(stage, ref, updated) SELECT 'profile', id, ? FROM (%s)", pick
	);
	int bad = dm_db_run(db, sql, "lii", dm_now(), q, k) != DM_OK;
	int64_t added = bad ? 0 : dm_db_changes(db);
	if (write_end(db, bad)) {
		dm_db_close(db);
		return 1;
	}
	printf("%lld profile jobs enqueued\n", (long long) added);
	dm_db_close(db);
	return 0;
}

// pools build [--pool access|mutation|q4|all] [--here]: with a daemon running, queue the build for
// it (it runs as the engine user, so spool restores stay reapable and keep/ stays the engine's);
// --here or no daemon builds in this process. pools status: what each pool holds and how far its
// search is
static int cmd_pools(int argc, char** argv) {
	const char* sub = argc > 1 ? argv[1] : "";
	if (!strcmp(sub, "build")) {
		dm_db* db = open_db();
		if (!db) return 1;
		dm_error e = {0};
		const char* w = flag_val(argc, argv, "--pool");
		if (!has_flag(argc, argv, "--here") && dm_daemon_alive(NULL)) {
			int qrc = dm_ctl_put(db, "pools:request", w ? w : "all");
			dm_db_close(db);
			if (qrc) {
				fprintf(stderr, "pools build: could not queue the request\n");
				return 1;
			}
			printf(
				"pools build queued for the daemon (%s); progress in logs/engine.log\n",
				w ? w : "all"
			);
			return 0;
		}
		int rc = dm_pools_build(db, w ? w : "all", &e);
		dm_db_close(db);
		if (rc) {
			fprintf(stderr, "pools build failed: %s\n", e.msg);
			return 1;
		}
		return 0;
	}
	if (!strcmp(sub, "status")) {
		static const char* const names[] = {"access", "mutation"};
		for (int i = 0; i < 2; i++) {
			char rel[96], p[PATH_MAX];
			dm_buf b = {0};
			snprintf(rel, sizeof rel, "keep/discovery/%s/pool.json", names[i]);
			dm_path(p, sizeof p, rel);
			if (dm_read_file(p, &b, 1u << 20, NULL))
				printf("%s: no pool built\n", names[i]);
			else
				printf("%s: %.*s", names[i], (int) b.n, (const char*) b.p);
			dm_buf_free(&b);
			snprintf(rel, sizeof rel, "keep/discovery/%s/last.json", names[i]);
			dm_path(p, sizeof p, rel);
			if (!dm_read_file(p, &b, 1u << 20, NULL)) {
				dm_buf_put(&b, "", 1);
				const char* q = strstr((const char*) b.p, "\"epoch\":");
				printf("  last epoch %lld\n", q ? atoll(q + 8) : 0LL);
			}
			dm_buf_free(&b);
		}
		return 0;
	}
	fprintf(
		stderr,
		"usage: derived pools build [--pool access|mutation|q4|all] [--here] | pools status\n"
	);
	return 1;
}

// m13 backfill: enqueue M13 sidecar jobs for snapshots priced before the stage existed (dry run
// unless --go); m13 report: write the M13 report now instead of at the next analysis
static int cmd_m13(int argc, char** argv) {
	const char* sub = argc > 1 ? argv[1] : "";
	if (!strcmp(sub, "report")) {
		char keep[PATH_MAX], out[PATH_MAX], ts[20], rel[96];
		dm_path(keep, sizeof keep, "keep");
		dm_utc(ts, dm_now());
		snprintf(rel, sizeof rel, "reports/m13-%s.json", ts);
		const char* o = flag_val(argc, argv, "--out");
		if (o)
			snprintf(out, sizeof out, "%s", o);
		else
			dm_path(out, sizeof out, rel);
		dm_error e = {0};
		if (dm_m13_analysis_run(keep, out, &e)) {
			fprintf(stderr, "m13 report failed: %s\n", e.msg);
			return 1;
		}
		printf("m13 report written to %s\n", out);
		return 0;
	}
	if (!strcmp(sub, "profile")) return m13_profile(argc, argv);
	if (!strcmp(sub, "simulate")) return dm_m13_simulate_main(argc, argv);
	if (strcmp(sub, "backfill")) {
		fprintf(
			stderr, "usage: derived m13 backfill [--q N] [--init] [--go] | m13 profile [--q N]"
					" [--per-family K] [--go] | m13 report [--out FILE] | m13 simulate <workload> "
					"[--classes F --report F]"
					" [--base-ns NS]\n"
		);
		return 1;
	}
	const char* qs = flag_val(argc, argv, "--q");
	int q = qs ? atoi(qs) : 0, init = has_flag(argc, argv, "--init"),
		go = has_flag(argc, argv, "--go");
	dm_db* db = open_db();
	if (!db) return 1;
	const char* where =
		"sn.status='priced' AND b.domain<>'synthetic' AND COALESCE(b.q,0)>=?"
		" AND (sn.ladder IS NOT 4 OR ?=1)"
		" AND NOT EXISTS (SELECT 1 FROM jobs j WHERE j.stage='m13' AND j.ref=sn.id)";
	char sql[700];
	snprintf(
		sql, sizeof sql,
		"SELECT count(*) FROM snapshots sn JOIN binaries b ON b.id=sn.binary WHERE %s", where
	);
	int64_t n = dm_db_i64(db, -1, sql, "ii", q, init);
	if (n < 0) {
		fprintf(stderr, "m13 backfill: cannot count snapshots\n");
		dm_db_close(db);
		return 1;
	}
	if (!go) {
		printf(
			"%lld priced snapshots without an m13 job (q >= %d%s); add --go to enqueue them\n",
			(long long) n, q, init ? ", instantiate images included" : ""
		);
		dm_db_close(db);
		return 0;
	}
	if (write_begin(db)) {
		dm_db_close(db);
		return 1;
	}
	snprintf(
		sql, sizeof sql,
		"INSERT OR IGNORE INTO jobs(stage, ref, updated) SELECT 'm13', sn.id, ?"
		" FROM snapshots sn JOIN binaries b ON b.id=sn.binary WHERE %s",
		where
	);
	int bad = dm_db_run(db, sql, "lii", dm_now(), q, init) != DM_OK;
	int64_t added = bad ? 0 : dm_db_changes(db);
	if (write_end(db, bad)) {
		dm_db_close(db);
		return 1;
	}
	printf("%lld m13 jobs enqueued\n", (long long) added);
	dm_db_close(db);
	return 0;
}

// #endregion

// #region adapt

static int copy_rel(const char* from_root, const char* to_root, const char* abs, dm_error* e) {
	size_t l = strlen(from_root);
	if (strncmp(abs, from_root, l) || abs[l] != '/')
		return dm_err_set(e, DM_EINVAL, "%s is outside %s", abs, from_root);
	char to[PATH_MAX], dir[PATH_MAX];
	snprintf(to, sizeof to, "%s%s", to_root, abs + l);
	snprintf(dir, sizeof dir, "%s", to);
	char* sl = strrchr(dir, '/');
	if (sl) *sl = 0;
	dm_buf b = {0};
	int rc = dm_mkdir_p(dir, e);
	if (!rc) rc = dm_read_file(abs, &b, (size_t) 1 << 30, e);
	if (!rc) rc = dm_write_file(to, b.p, b.n, e);
	dm_buf_free(&b);
	return rc;
}

static int adapt_row(void* u, sqlite3_stmt* st) {
	(void) u;
	printf(
		"%-28s %8.4f %6d %6d %6d %5d\n", (const char*) sqlite3_column_text(st, 0),
		sqlite3_column_double(st, 1), sqlite3_column_int(st, 2), sqlite3_column_int(st, 3),
		sqlite3_column_int(st, 4), sqlite3_column_int(st, 5)
	);
	return 0;
}

// adapt sync: load ROOT/adapters into the registry and enqueue their jobs; adapt list: registry and
// workloads; adapt ingest <dir>: ingest an adapter output made outside the engine (copied into the
// spool first when it lies elsewhere)
static int cmd_adapt(int argc, char** argv) {
	const char* sub = argc > 1 ? argv[1] : "";
	dm_db* db = NULL;
	if (!strcmp(sub, "sync")) {
		if (!(db = open_db())) return 1;
		char dir[PATH_MAX];
		dm_path(dir, sizeof dir, "adapters");
		int na = 0, nj = 0;
		dm_error e = {0};
		int rc = dm_adapt_sync(db, dir, &na, &nj, &e);
		dm_db_close(db);
		if (rc) {
			fprintf(stderr, "adapt sync: %s\n", e.msg);
			return 1;
		}
		printf("%d adapters registered, %d jobs enqueued\n", na, nj);
		return 0;
	}
	if (!strcmp(sub, "list")) {
		if (!(db = open_db())) return 1;
		printf("%-28s %8s %6s %6s %6s %5s\n", "adapter", "prio", "jobs", "done", "failed", "q4");
		dm_db_each(
			db,
			"SELECT a.id, a.prio,"
			" (SELECT count(*) FROM jobs j JOIN adapt_jobs aj ON aj.id=j.ref WHERE j.stage='adapt' "
			"AND aj.adapter=a.id),"
			" (SELECT count(*) FROM jobs j JOIN adapt_jobs aj ON aj.id=j.ref WHERE j.stage='adapt' "
			"AND aj.adapter=a.id"
			"  AND j.status='done'),"
			" (SELECT count(*) FROM jobs j JOIN adapt_jobs aj ON aj.id=j.ref WHERE j.stage='adapt' "
			"AND aj.adapter=a.id"
			"  AND j.status='failed'),"
			" (SELECT count(*) FROM workloads w WHERE w.adapter=a.id AND w.q>=4)"
			" FROM adapters a ORDER BY a.prio DESC, a.id",
			"", adapt_row, NULL
		);
		dm_db_close(db);
		return 0;
	}
	if (!strcmp(sub, "ingest") && argc > 2) {
		dm_adapt_manifest* m = dm_adapt_manifest_new();
		dm_error e = {0};
		char src[PATH_MAX];
		if (!m || !realpath(argv[2], src)) {
			fprintf(stderr, "adapt ingest: %s is not a readable directory\n", argv[2]);
			free(m);
			return 1;
		}
		if (dm_adapt_manifest_load(src, m, &e)) {
			fprintf(stderr, "adapt ingest: %s\n", e.msg);
			free(m);
			return 1;
		}
		char dir[PATH_MAX];
		snprintf(dir, sizeof dir, "%s", src);
		if (!dm_path_inside(dm_spool_root(), src)) {
			snprintf(
				dir, sizeof dir, "%s/adapt/ingest/%s-%s-%lld", dm_spool_root(), m->adapter, m->size,
				(long long) dm_now()
			);
			char mf[PATH_MAX];
			snprintf(mf, sizeof mf, "%s/manifest.json", src);
			int rc = copy_rel(src, dir, mf, &e);
			for (int i = 0; !rc && i < m->nb; i++)
				for (int k = 0; !rc && k < m->nmem; k++)
					if (m->b[i].path[k][0]) rc = copy_rel(src, dir, m->b[i].path[k], &e);
			for (int i = 0; !rc && i < m->nmod; i++)
				if (m->mod[i].file[0]) rc = copy_rel(src, dir, m->mod[i].file, &e);
			if (!rc && m->output[0]) rc = copy_rel(src, dir, m->output, &e);
			if (rc) {
				fprintf(stderr, "adapt ingest: copy into the spool failed: %s\n", e.msg);
				dm_adapt_manifest_free(m);
				free(m);
				return 1;
			}
		}
		dm_adapt_manifest_free(m);
		free(m);
		if (!(db = open_db())) return 1;
		dm_adapt_result r;
		int rc = dm_adapt_ingest(db, dir, (int) dm_ctl_i64(db, "run", 0), 0, &r, &e);
		dm_db_close(db);
		if (rc) {
			fprintf(stderr, "adapt ingest: %s\n", e.msg);
			return 1;
		}
		printf(
			"ingested workload %lld: binary %lld, %d snapshots, %u pages changed (max %u, peak "
			"%u), q %d%s\n",
			(long long) r.workload, (long long) r.binary, r.nsnaps, r.pages_changed, r.max_changed,
			r.peak_pages, r.q,
			r.sem == 1   ? " (verified)"
			: r.sem == 2 ? " (self-reported)"
						 : ""
		);
		return 0;
	}
	fprintf(stderr, "usage: derived adapt sync | adapt list | adapt ingest <dir>\n");
	return 1;
}

// #endregion

static int usage(void) {
	fprintf(
		stderr,
		"usage: derived <command>\n"
		"  status [--json] | top [--every S] [--count N] | progress | report [--full] [--frozen] | "
		"tail [N] | errors [--stage S] [--limit N]\n"
		"  pause|resume [stage...] | stop [--now] | restart | set key=value... | get [key]\n"
		"  corpus add|check <yaml> | corpus list | corpus disable <id> | import <dir>\n"
		"  import-snapshots <dir> --label L [--module <wasm>] [--group train|validation] [--here]\n"
		"  retag-snapshots <label|prefix*> | --list <file> --group train|validation [--here]\n"
		"  gen-synthetic <n> [--seed S] [--label L]\n"
		"  retry|discard|reprocess [--stage S] [--source ID] [--sha SHA] [--error TEXT] [--ref N]\n"
		"  archive [--label L] | new-run --label L [--corpus file] | reap [--dry-run]\n"
		"  m13 backfill [--q N] [--init] [--go] | m13 profile [--q N] [--per-family K] [--go] | "
		"m13 report [--out FILE]\n"
		"  m13 simulate <workload> [--classes F --report F] [--base-ns NS] | m13 simulate all "
		"--report F\n"
		"  adapt sync | adapt list | adapt ingest <dir>\n"
		"  alloc backfill [--per-family N]\n"
		"  p4 ladder <chain-dir>... --module <wasm> --out <json>\n"
		"  p4 packstrings <pack-dir> <chain-dir>... --module <wasm> --out <json>\n"
		"  p4 provenance <image.mem>... --module <wasm> --pack <dir> --out <json> [--base]\n"
		"    --train <image.mem>... (the same site's train images)\n"
		"  p4 zendcensus <chain-dir>... --module <wasm> --out <json> [--unsigned] [--live]\n"
		"  p4 zendcensus <image.mem>... --rank-unknown --module <wasm> --out <json> --txt <file>\n"
		"    [--top-per-image <k>]\n"
		"  p4 fields <chain-dir|image.mem>... --module <wasm> --out <json> [--dict-from "
		"<train-list>]\n"
		"  pools build [--pool access|mutation|q4|all] [--here] | pools status\n"
		"  night [status|skip|resume|on|off] | requalify | repair-parents [--go] | checkpoint "
		"[--hours H] | r2 check | selftest | daemon [--foreground]\n"
	);
	return 1;
}

int dm_ctl_main(int argc, char** argv) {
	if (argc < 1) return usage();
	const char* c = argv[0];
	if (!strcmp(c, "status")) return cmd_status(argc, argv);
	if (!strcmp(c, "top")) return cmd_top(argc, argv);
	if (!strcmp(c, "progress")) return cmd_progress();
	if (!strcmp(c, "report")) {
		dm_db* db = open_db();
		if (!db) return 1;
		dm_buf b = {0};
		dm_report_build(db, has_flag(argc, argv, "--full"), has_flag(argc, argv, "--frozen"), &b);
		fwrite(b.p, 1, b.n, stdout);
		dm_buf_free(&b);
		dm_db_close(db);
		return 0;
	}
	if (!strcmp(c, "tail")) return cmd_tail(argc, argv);
	if (!strcmp(c, "errors")) return cmd_errors(argc, argv);
	if (!strcmp(c, "pause")) return cmd_pause(argc, argv, 1);
	if (!strcmp(c, "resume")) return cmd_pause(argc, argv, 0);
	if (!strcmp(c, "stop")) return cmd_stop(argc, argv);
	if (!strcmp(c, "restart")) return cmd_restart(argc, argv);
	if (!strcmp(c, "p4") && argc > 1 && !strcmp(argv[1], "extent"))
		return dm_p4_extent_main(argc, argv);
	if (!strcmp(c, "p4") && argc > 1 && !strcmp(argv[1], "zendcensus"))
		return dm_p4_zend_main(argc, argv);
	if (!strcmp(c, "p4") && argc > 1 && !strcmp(argv[1], "packstrings"))
		return dm_p4_packstrings_main(argc, argv);
	if (!strcmp(c, "p4") && argc > 1 && !strcmp(argv[1], "provenance"))
		return dm_p4_prov_main(argc, argv);
	if (!strcmp(c, "p4") && argc > 1 && !strcmp(argv[1], "d13")) return dm_p4_d13_main(argc, argv);
	if (!strcmp(c, "p4") && argc > 1 && !strcmp(argv[1], "fields"))
		return dm_p4_fields_main(argc, argv);
	if (!strcmp(c, "p4")) return dm_p4_main(argc, argv);
	if (!strcmp(c, "set")) return cmd_set(argc, argv);
	if (!strcmp(c, "get")) return cmd_get(argc, argv);
	if (!strcmp(c, "corpus")) return cmd_corpus(argc, argv);
	if (!strcmp(c, "import")) return cmd_import(argc, argv);
	if (!strcmp(c, "import-snapshots")) return dm_import_snapshots_main(argc, argv);
	if (!strcmp(c, "retag-snapshots")) return dm_retag_snapshots_main(argc, argv);
	if (!strcmp(c, "gen-synthetic")) return dm_gen_synthetic_main(argc, argv);
	if (!strcmp(c, "retry")) return cmd_retry(argc, argv);
	if (!strcmp(c, "discard")) return cmd_discard(argc, argv);
	if (!strcmp(c, "reprocess")) return cmd_reprocess(argc, argv);
	if (!strcmp(c, "archive")) return cmd_archive(argc, argv);
	if (!strcmp(c, "new-run")) return cmd_new_run(argc, argv);
	if (!strcmp(c, "reap")) return cmd_reap(argc, argv);
	if (!strcmp(c, "requalify")) return cmd_requalify();
	if (!strcmp(c, "repair-parents")) return cmd_repair_parents(argc, argv);
	if (!strcmp(c, "night")) return cmd_night(argc, argv);
	if (!strcmp(c, "m13")) return cmd_m13(argc, argv);
	if (!strcmp(c, "pools")) return cmd_pools(argc, argv);
	if (!strcmp(c, "adapt")) return cmd_adapt(argc, argv);
	if (!strcmp(c, "alloc")) return cmd_alloc(argc, argv);
	if (!strcmp(c, "checkpoint")) return cmd_checkpoint(argc, argv);
	if (!strcmp(c, "r2")) return cmd_r2(argc, argv);
	if (!strcmp(c, "selftest")) return cmd_selftest();
	if (!strcmp(c, "daemon")) return dm_daemon_run(has_flag(argc, argv, "--foreground"));
#ifdef DM_TEST
	if (!strcmp(c, "testjob")) return cmd_testjob(argc, argv);
#endif
	return usage();
}

// #endregion
