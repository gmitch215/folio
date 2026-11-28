#include <dirent.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "engine.h"
#include "p4d13.h"
#include "stage.h"
#include "util.h"

#include "../../vendor/cjson/cJSON.h"

// header and records as ledger.mjs writes them: five little-endian u32 per event
#define LEDGER_MAGIC 0x4c574643u
#define LEDGER_HDR 16u
#define LEDGER_REC 20u
#define LEDGER_FREE 2u
#define LEDGER_REALLOC_OUT 3u
#define LEDGER_UNSUPPORTED 9u

#define REGIME "reference-conditioned: ledger replayed to the manifest's event count"
#define POPULATION "snapshots with a ledger (<stem>.ledger.bin) in the given chain dirs"

// [start, end) pairs; sorted and disjoint after gather()
typedef struct {
	uint64_t (*v)[2];
	size_t n;
	uint64_t bytes;
} ivs;

typedef struct {
	int mode_is_authoritative;
	char mode[16], family[32];
	double confidence;
	size_t dead_ranges, blocks;
	uint64_t dead_bytes, block_bytes;
	size_t falsely_dead_ranges;
	uint64_t falsely_dead_bytes, falsely_live_bytes, agree_bytes, classified_bytes;
	uint64_t unexplained_live_bytes;
} d13_row;

typedef struct {
	size_t n, errors, recognized;
	size_t falsely_dead_ranges;
	uint64_t falsely_dead_bytes, falsely_live_bytes, agree_bytes, classified_bytes;
	uint64_t live_bytes, unexplained;
} d13_sum;

// slot.state: 0 never used, 1 live, 2 freed (kept so probe chains stay intact)
typedef struct {
	uint32_t addr, usable;
	uint8_t state;
} slot;

typedef struct {
	slot* t;
	size_t mask, live;
} table;

static uint32_t le32(const uint8_t* p) {
	return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

static int has_suffix(const char* s, const char* suf) {
	size_t n = strlen(s), k = strlen(suf);
	return n >= k && strcmp(s + n - k, suf) == 0;
}

static int cmp_name(const void* a, const void* b) {
	return strcmp(*(char* const*) a, *(char* const*) b);
}

static int cmp_start(const void* a, const void* b) {
	uint64_t x = (*(const uint64_t (*)[2]) a)[0], y = (*(const uint64_t (*)[2]) b)[0];
	return x < y ? -1 : x > y;
}

static size_t home(uint32_t addr, size_t mask) {
	return (size_t) (((uint64_t) addr * 0x9E3779B97F4A7C15ull) >> 32) & mask;
}

static slot* find(const table* t, uint32_t addr) {
	size_t h = home(addr, t->mask);
	for (size_t k = 0; k <= t->mask; k++, h = (h + 1) & t->mask) {
		slot* s = &t->t[h];
		if (s->state == 0) return NULL;
		if (s->state == 1 && s->addr == addr) return s;
	}
	return NULL;
}

static slot* insert(table* t, uint32_t addr) {
	for (size_t h = home(addr, t->mask);; h = (h + 1) & t->mask) {
		slot* s = &t->t[h];
		if (s->state != 1) {
			s->addr = addr;
			s->state = 1;
			return s;
		}
	}
}

// replays the first upto events into t; returns the anomaly count
static size_t replay(const uint8_t* recs, uint32_t upto, table* t, uint64_t* bytes) {
	size_t anomalies = 0;
	for (uint32_t i = 0; i < upto; i++) {
		const uint8_t* r = recs + (size_t) i * LEDGER_REC;
		uint32_t kind = le32(r), addr = le32(r + 4), usable = le32(r + 12);
		if (kind == LEDGER_FREE || kind == LEDGER_REALLOC_OUT) {
			slot* s = find(t, addr);
			if (!s) {
				anomalies++;
				continue;
			}
			if (s->usable != usable) anomalies++;
			*bytes -= s->usable;
			s->state = 2;
			t->live--;
		}
		else if (kind == LEDGER_UNSUPPORTED) {
			anomalies++;
		}
		else {
			slot* s = find(t, addr);
			if (s) {
				anomalies++;
				*bytes -= s->usable;
				s->usable = usable;
			}
			else {
				s = insert(t, addr);
				s->usable = usable;
				t->live++;
			}
			*bytes += usable;
		}
	}
	return anomalies;
}

// the live payloads as sorted, merged intervals; the caller frees out->v
static int gather(const table* t, ivs* out) {
	size_t n = 0;
	for (size_t h = 0; h <= t->mask; h++) n += t->t[h].state == 1;
	uint64_t (*raw)[2] = malloc((n ? n : 1) * sizeof *raw);
	if (!raw) return DM_ENOMEM;
	size_t k = 0;
	for (size_t h = 0; h <= t->mask; h++) {
		const slot* s = &t->t[h];
		if (s->state != 1 || !s->usable) continue;
		raw[k][0] = s->addr;
		raw[k][1] = (uint64_t) s->addr + s->usable;
		k++;
	}
	qsort(raw, k, sizeof *raw, cmp_start);
	size_t m = 0;
	uint64_t bytes = 0;
	for (size_t i = 0; i < k; i++) {
		if (m && raw[i][0] <= raw[m - 1][1]) {
			if (raw[i][1] > raw[m - 1][1]) raw[m - 1][1] = raw[i][1];
			continue;
		}
		raw[m][0] = raw[i][0];
		raw[m][1] = raw[i][1];
		m++;
	}
	for (size_t i = 0; i < m; i++) bytes += raw[i][1] - raw[i][0];
	out->v = raw;
	out->n = m;
	out->bytes = bytes;
	return DM_OK;
}

// overlap of two sorted, disjoint lists; runs gets the number of maximal overlapping stretches
static uint64_t inter(
	const uint64_t (*a)[2], size_t na, const uint64_t (*b)[2], size_t nb, size_t* runs
) {
	uint64_t total = 0, last_end = UINT64_MAX;
	size_t i = 0, j = 0;
	if (runs) *runs = 0;
	while (i < na && j < nb) {
		uint64_t s = a[i][0] > b[j][0] ? a[i][0] : b[j][0];
		uint64_t e = a[i][1] < b[j][1] ? a[i][1] : b[j][1];
		if (s < e) {
			total += e - s;
			if (runs && s != last_end) (*runs)++;
			last_end = e;
		}
		if (a[i][1] < b[j][1])
			i++;
		else
			j++;
	}
	return total;
}

// the recognizer's map against the ledger's live set
static void measure(const dm_alloc_map* map, const ivs* live, d13_row* r) {
	memset(r, 0, sizeof *r);
	snprintf(r->mode, sizeof r->mode, "%s", map->mode);
	snprintf(r->family, sizeof r->family, "%s", map->family);
	r->mode_is_authoritative = strcmp(map->mode, "authoritative") == 0;
	r->confidence = map->confidence;
	r->dead_ranges = map->nranges;
	r->dead_bytes = map->dead_bytes;
	r->blocks = map->nblocks;
	for (size_t i = 0; i < map->nblocks; i++)
		r->block_bytes += map->blocks[i][1] - map->blocks[i][0];
	size_t runs = 0;
	uint64_t dead_live = inter(live->v, live->n, map->ranges, map->nranges, &runs);
	uint64_t block_live = inter(live->v, live->n, map->blocks, map->nblocks, NULL);
	r->falsely_dead_ranges = runs;
	r->falsely_dead_bytes = dead_live;
	r->falsely_live_bytes = r->block_bytes - block_live;
	r->agree_bytes = block_live + (r->dead_bytes - dead_live);
	r->classified_bytes = r->block_bytes + r->dead_bytes;
	r->unexplained_live_bytes = live->bytes - block_live - dead_live;
}

// 1 with the events in *out, 0 when the manifest has none, -1 when it is malformed
static int manifest_events(const char* path, uint64_t* out, dm_error* e) {
	struct stat sb;
	if (stat(path, &sb) != 0) return 0;
	dm_buf b = {0};
	if (dm_read_file(path, &b, 1u << 20, e) != DM_OK) {
		dm_buf_free(&b);
		return -1;
	}
	dm_buf_put(&b, "", 1);
	cJSON* j = cJSON_Parse((const char*) b.p);
	dm_buf_free(&b);
	const cJSON* v = j ? cJSON_GetObjectItemCaseSensitive(j, "events") : NULL;
	int rc = cJSON_IsNumber(v) && v->valuedouble >= 0 ? 1 : 0;
	if (rc) *out = (uint64_t) v->valuedouble;
	if (!j || !cJSON_IsObject(j)) rc = -1;
	cJSON_Delete(j);
	return rc;
}

// one snapshot checked in both modes; returns 0 with s filled, or 1 with s->msg saying why
static int check_snapshot(
	const char* dir, const char* name, const dm_static* st, d13_row* inferred,
	d13_row* authoritative, uint64_t* replayed, uint64_t* ledger_live, size_t* anomalies,
	uint64_t* manifest_ev, int* has_manifest_ev, char* msg, size_t msgn
) {
	size_t stem = strlen(name) - 4;
	char snap[PATH_MAX], lp[PATH_MAX], mp[PATH_MAX];
	snprintf(snap, sizeof snap, "%s/%s", dir, name);
	snprintf(lp, sizeof lp, "%s/%.*s.ledger.bin", dir, (int) stem, name);
	snprintf(mp, sizeof mp, "%s/%.*s.manifest.json", dir, (int) stem, name);
	dm_error e = {0};
	dm_buf lb = {0};
	if (dm_read_file(lp, &lb, 1u << 30, &e) != DM_OK || lb.n < LEDGER_HDR ||
		le32(lb.p) != LEDGER_MAGIC || le32(lb.p + 8) != LEDGER_REC) {
		snprintf(msg, msgn, "%s is not a ledger file", lp);
		dm_buf_free(&lb);
		return 1;
	}
	uint32_t count = le32(lb.p + 12);
	if (lb.n < LEDGER_HDR + (uint64_t) count * LEDGER_REC) {
		snprintf(msg, msgn, "%s is shorter than its count", lp);
		dm_buf_free(&lb);
		return 1;
	}
	int mrc = manifest_events(mp, manifest_ev, &e);
	if (mrc < 0) {
		snprintf(msg, msgn, "%s: %s", mp, e.msg[0] ? e.msg : "malformed");
		dm_buf_free(&lb);
		return 1;
	}
	*has_manifest_ev = mrc;
	uint32_t upto = mrc && *manifest_ev < count ? (uint32_t) *manifest_ev : count;

	size_t cap = 16;
	while (cap < 2 * (size_t) upto + 16) cap <<= 1;
	table t = {calloc(cap, sizeof(slot)), cap - 1, 0};
	if (!t.t) {
		snprintf(msg, msgn, "out of memory for the replay");
		dm_buf_free(&lb);
		return 1;
	}
	uint64_t bytes = 0;
	*anomalies = replay(lb.p + LEDGER_HDR, upto, &t, &bytes);
	*replayed = upto;
	ivs live = {0};
	int grc = gather(&t, &live);
	free(t.t);
	dm_buf_free(&lb);
	*ledger_live = bytes;
	if (grc != DM_OK) {
		snprintf(msg, msgn, "out of memory for the live set");
		return 1;
	}

	dm_mem m;
	int rc = dm_snapshot_load(snap, &m, &e);
	if (rc != DM_OK) {
		snprintf(msg, msgn, "%s", e.msg);
		free(live.v);
		return 1;
	}
	dm_alloc_map map;
	rc = dm_alloc_recognize(&m, st, &map, &e);
	if (rc != DM_OK) {
		snprintf(msg, msgn, "inferred recognizer: %s", e.msg);
		dm_mem_free(&m);
		free(live.v);
		return 1;
	}
	measure(&map, &live, inferred);
	dm_alloc_map_free(&map);
	memset(&e, 0, sizeof e);
	rc = dm_alloc_recognize_snapshot(snap, &m, st, &map, &e);
	if (rc != DM_OK) {
		snprintf(msg, msgn, "authoritative recognizer: %s", e.msg);
		dm_mem_free(&m);
		free(live.v);
		return 1;
	}
	measure(&map, &live, authoritative);
	dm_alloc_map_free(&map);
	dm_mem_free(&m);
	free(live.v);
	return 0;
}

static void add_sum(d13_sum* s, const d13_row* r, int recognized) {
	s->n++;
	if (recognized) s->recognized++;
	s->falsely_dead_ranges += r->falsely_dead_ranges;
	s->falsely_dead_bytes += r->falsely_dead_bytes;
	s->falsely_live_bytes += r->falsely_live_bytes;
	s->agree_bytes += r->agree_bytes;
	s->classified_bytes += r->classified_bytes;
	s->unexplained += r->unexplained_live_bytes;
}

static int sum_met(const d13_sum* s) {
	return s->errors == 0 && s->n > 0 && s->recognized == s->n && s->falsely_dead_ranges == 0;
}

static cJSON* row_json(const d13_row* r) {
	cJSON* o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "mode", r->mode);
	cJSON_AddStringToObject(o, "family", r->family);
	cJSON_AddNumberToObject(o, "confidence", r->confidence);
	cJSON_AddNumberToObject(o, "dead_ranges", (double) r->dead_ranges);
	cJSON_AddNumberToObject(o, "dead_bytes", (double) r->dead_bytes);
	cJSON_AddNumberToObject(o, "blocks", (double) r->blocks);
	cJSON_AddNumberToObject(o, "block_bytes", (double) r->block_bytes);
	cJSON_AddNumberToObject(o, "falsely_dead_ranges", (double) r->falsely_dead_ranges);
	cJSON_AddNumberToObject(o, "falsely_dead_bytes", (double) r->falsely_dead_bytes);
	cJSON_AddNumberToObject(o, "falsely_live_bytes", (double) r->falsely_live_bytes);
	cJSON_AddNumberToObject(o, "agree_bytes", (double) r->agree_bytes);
	cJSON_AddNumberToObject(o, "classified_bytes", (double) r->classified_bytes);
	cJSON_AddNumberToObject(o, "unexplained_live_bytes", (double) r->unexplained_live_bytes);
	return o;
}

static cJSON* sum_json(const d13_sum* s) {
	cJSON* o = cJSON_CreateObject();
	cJSON_AddNumberToObject(o, "n", (double) s->n);
	cJSON_AddNumberToObject(o, "errors", (double) s->errors);
	cJSON_AddNumberToObject(o, "recognized", (double) s->recognized);
	cJSON_AddNumberToObject(o, "falsely_dead_ranges", (double) s->falsely_dead_ranges);
	cJSON_AddNumberToObject(o, "falsely_dead_bytes", (double) s->falsely_dead_bytes);
	cJSON_AddNumberToObject(o, "falsely_live_bytes", (double) s->falsely_live_bytes);
	cJSON_AddNumberToObject(o, "ledger_live_bytes", (double) s->live_bytes);
	cJSON_AddNumberToObject(o, "unexplained_live_bytes", (double) s->unexplained);
	if (s->classified_bytes) {
		double share = (double) s->agree_bytes / (double) s->classified_bytes;
		cJSON_AddNumberToObject(o, "agreement_share", share);
	}
	else
		cJSON_AddNullToObject(o, "agreement_share");
	cJSON_AddBoolToObject(o, "met", sum_met(s));
	return o;
}

// one chain dir, both modes; appends its object to darr and clears *all when a mode is not met
static int run_dir(const char* dir, const dm_static* st, cJSON* darr, int* all) {
	DIR* d = opendir(dir);
	if (!d) {
		fprintf(stderr, "p4 d13: cannot open %s\n", dir);
		return 1;
	}
	char** names = NULL;
	size_t nn = 0, cap = 0;
	struct dirent* de;
	while ((de = readdir(d)) != NULL) {
		if (!has_suffix(de->d_name, ".mem") || has_suffix(de->d_name, ".peak.mem")) continue;
		if (nn == cap) {
			size_t nc = cap ? cap * 2 : 64;
			char** g = realloc(names, nc * sizeof *names);
			if (!g) {
				closedir(d);
				return 1;
			}
			names = g;
			cap = nc;
		}
		names[nn++] = strdup(de->d_name);
	}
	closedir(d);
	qsort(names, nn, sizeof *names, cmp_name);

	char clean[PATH_MAX];
	snprintf(clean, sizeof clean, "%s", dir);
	size_t cl = strlen(clean);
	while (cl > 1 && clean[cl - 1] == '/') clean[--cl] = 0;
	const char* base = strrchr(clean, '/');
	base = base ? base + 1 : clean;

	cJSON* o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "dir", base);
	cJSON* rows = cJSON_AddArrayToObject(o, "snapshots");
	cJSON* without = cJSON_AddArrayToObject(o, "without_ledger");
	d13_sum si = {0}, sa = {0};
	for (size_t i = 0; i < nn; i++) {
		size_t stem = strlen(names[i]) - 4;
		char lp[PATH_MAX];
		snprintf(lp, sizeof lp, "%s/%.*s.ledger.bin", clean, (int) stem, names[i]);
		struct stat sb;
		if (stat(lp, &sb) != 0) {
			cJSON_AddItemToArray(without, cJSON_CreateString(names[i]));
			continue;
		}
		d13_row ri, ra;
		uint64_t replayed = 0, ledger_live = 0, mev = 0;
		size_t anomalies = 0;
		int has_mev = 0;
		char msg[512] = "";
		cJSON* row = cJSON_CreateObject();
		cJSON_AddStringToObject(row, "name", names[i]);
		if (check_snapshot(
				clean, names[i], st, &ri, &ra, &replayed, &ledger_live, &anomalies, &mev, &has_mev,
				msg, sizeof msg
			)) {
			si.errors++;
			sa.errors++;
			cJSON_AddStringToObject(row, "error", msg);
			fprintf(stderr, "p4 d13: %s: %s\n", names[i], msg);
		}
		else {
			si.live_bytes += ledger_live;
			sa.live_bytes += ledger_live;
			add_sum(&si, &ri, strcmp(ri.family, "none") != 0);
			add_sum(&sa, &ra, ra.mode_is_authoritative);
			cJSON_AddNumberToObject(row, "events", (double) replayed);
			if (has_mev)
				cJSON_AddNumberToObject(row, "manifest_events", (double) mev);
			else
				cJSON_AddNullToObject(row, "manifest_events");
			cJSON_AddNumberToObject(row, "anomalies", (double) anomalies);
			cJSON_AddNumberToObject(row, "ledger_live_bytes", (double) ledger_live);
			cJSON_AddItemToObject(row, "inferred", row_json(&ri));
			cJSON_AddItemToObject(row, "authoritative", row_json(&ra));
		}
		cJSON_AddItemToArray(rows, row);
	}
	for (size_t i = 0; i < nn; i++) free(names[i]);
	free(names);

	int met_i = sum_met(&si), met_a = sum_met(&sa);
	if (!met_i || !met_a) *all = 0;
	cJSON_AddItemToObject(o, "inferred", sum_json(&si));
	cJSON_AddItemToObject(o, "authoritative", sum_json(&sa));
	cJSON_AddItemToArray(darr, o);
	printf(
		"d13 %s: n=%zu inferred met=%s (falsely dead ranges %zu, recognized %zu) "
		"authoritative met=%s (falsely dead ranges %zu, recognized %zu)\n",
		base, si.n, met_i ? "yes" : "no", si.falsely_dead_ranges, si.recognized,
		met_a ? "yes" : "no", sa.falsely_dead_ranges, sa.recognized
	);
	return 0;
}

int dm_p4_d13(
	const char* const* dirs, int nd, const dm_static* st, const char* module, const char* out,
	dm_error* err
) {
	cJSON* root = cJSON_CreateObject();
	cJSON_AddStringToObject(root, "regime", REGIME);
	cJSON_AddStringToObject(root, "population", POPULATION);
	cJSON* mod = cJSON_AddObjectToObject(root, "module");
	if (module) cJSON_AddStringToObject(mod, "path", module);
	cJSON* darr = cJSON_AddArrayToObject(root, "dirs");
	int all = nd > 0, rc = 0;
	for (int i = 0; i < nd; i++) {
		if (run_dir(dirs[i], st, darr, &all)) rc = 1;
	}
	cJSON_AddBoolToObject(root, "d13_met", all && !rc);
	char* txt = cJSON_Print(root);
	if (!txt)
		rc = dm_err_set(err, DM_ENOMEM, "d13: out of memory");
	else if (dm_write_file(out, txt, strlen(txt), err) != DM_OK)
		rc = 1;
	free(txt);
	cJSON_Delete(root);
	return rc;
}

// derived p4 d13 <chain-dir>... --module <wasm> --out <json>
int dm_p4_d13_main(int argc, char** argv) {
	const char *module = NULL, *out = NULL;
	const char* dirs[256];
	int nd = 0;
	for (int i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--module") && i + 1 < argc)
			module = argv[++i];
		else if (!strcmp(argv[i], "--out") && i + 1 < argc)
			out = argv[++i];
		else if (nd < 256)
			dirs[nd++] = argv[i];
		else {
			fprintf(stderr, "p4 d13: more than 256 chain dirs\n");
			return 1;
		}
	}
	if (argc < 2 || strcmp(argv[1], "d13") != 0 || !module || !out || nd == 0) {
		fprintf(stderr, "usage: derived p4 d13 <chain-dir>... --module <wasm> --out <json>\n");
		return 1;
	}
	dm_error e = {0};
	dm_buf mb = {0};
	if (dm_read_file(module, &mb, 1u << 28, &e) != DM_OK) {
		fprintf(stderr, "p4 d13: %s\n", e.msg);
		return 1;
	}
	dm_static* st = NULL;
	if (dm_static_analyze(mb.p, mb.n, &st, &e) != DM_OK) {
		fprintf(stderr, "p4 d13: module: %s\n", e.msg);
		dm_buf_free(&mb);
		return 1;
	}
	int rc = dm_p4_d13(dirs, nd, st, module, out, &e);
	if (rc) fprintf(stderr, "p4 d13: %s\n", e.msg);
	dm_static_free(st);
	dm_buf_free(&mb);
	return rc;
}
