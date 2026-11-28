#include <dirent.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "engine.h"
#include "p4extent.h"
#include "util.h"

#include "../../vendor/cjson/cJSON.h"

// header and records as ledger.mjs writes them: five little-endian u32 per event
#define LEDGER_MAGIC 0x4c574643u
#define LEDGER_HDR 16u
#define LEDGER_REC 20u
#define LEDGER_FREE 2u
#define LEDGER_REALLOC_OUT 3u
#define LEDGER_UNSUPPORTED 9u

// dlmalloc 2.8 offsets for the ledger85 build; footprint == seg.size is checked per snapshot
#define PAGE 65536u
#define FENCE 40u
#define MIN_CHUNK 16u
#define OFF_FOOTPRINT 432u
#define OFF_MAX_FOOTPRINT 436u
#define FENCE_HEAD_OFF 36u

#define REGIME                                                                                     \
	"reference-conditioned: placement from the manifest, with the ledger replayed "                \
	"to the boundary's event count; no codec, no ratio"
#define POPULATION                                                                                 \
	"capture boundary snapshots and peak copies with a valid manifest and ledger "                 \
	"in the given chain dirs"
#define CHECK_BITS                                                                                 \
	"bit0 seg.base==heap_base, bit1 seg.base+seg.size==brk, bit2 top+topsize+40==brk, "            \
	"bit3 top header==topsize|1, bit4 footprint==seg.size, bit5 fencepost head==40, "              \
	"bit6 no live block above top"
#define MAX_EXCL 32
#define MIB 1048576.0

// batch 1: the first valid boundary snapshot of each dir below
static const char* const batch_dirs[] = {
	"drupal-admin",      "drupal-boot",         "drupal-error",
	"drupal-warm",       "drupal-warm-admin",   "drupal-warm-admin-bust",
	"drupal-warm-bust",  "drupal-write",        "thunder-admin",
	"thunder-warm-bust", "thunder-warm-cached", "thunder-write",
};
#define NBATCH ((int) (sizeof batch_dirs / sizeof batch_dirs[0]))

static const char* const sites[] = {"drupal", "thunder", "varbase"};
#define NSITES ((int) (sizeof sites / sizeof sites[0]))

typedef struct {
	uint32_t addr, usable;
} alloc;

typedef struct {
	alloc* v;
	size_t n;
} alset;

// slot.state: 0 never used, 1 live, 2 freed (kept so probe chains stay intact)
typedef struct {
	uint32_t addr, usable;
	uint8_t state;
} slot;

typedef struct {
	char dname[128], site[16], stem[128], chain[160];
	char mem_path[PATH_MAX], led_path[PATH_MAX];
	int peak, has_peak, live_agree, consistent, top_bound, has_next;
	uint32_t seq, checks;
	uint64_t events, mem, heap_base, brk, stack_hi, data_end, mstate, sizeof_mstate;
	uint64_t off_top, off_topsize, off_seg, man_live_bytes, anomalies, chunk_overhead;
	uint64_t top, topsize, top_head, seg_base, seg_size, footprint, max_footprint, fence_head;
	uint64_t live_n, live_bytes, live_end, mstate_end, floor_h, trailing, top_need, target,
		reduction;
	uint64_t pers_n, pers_bytes, pers_end;
} row;

typedef struct {
	row* rows;
	size_t n, cap;
	char** skips;
	size_t ns, sc;
} acc;

static uint32_t le32(const uint8_t* p) {
	return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}

static int has_suffix(const char* s, const char* suf) {
	size_t n = strlen(s), k = strlen(suf);
	return n >= k && strcmp(s + n - k, suf) == 0;
}

static int cmp_str(const void* a, const void* b) {
	return strcmp(*(char* const*) a, *(char* const*) b);
}

static int cmp_double(const void* a, const void* b) {
	double x = *(const double*) a, y = *(const double*) b;
	return x < y ? -1 : x > y;
}

static int cmp_alloc(const void* a, const void* b) {
	const alloc *x = a, *y = b;
	if (x->addr != y->addr) return x->addr < y->addr ? -1 : 1;
	return x->usable < y->usable ? -1 : x->usable > y->usable;
}

static int cmp_row(const void* a, const void* b) {
	const row *x = a, *y = b;
	int c = strcmp(x->dname, y->dname);
	if (c) return c;
	c = strcmp(x->chain, y->chain);
	if (c) return c;
	if (x->peak != y->peak) return x->peak - y->peak;
	return x->seq < y->seq ? -1 : x->seq > y->seq;
}

static int fail(char* why, size_t n, const char* msg) {
	snprintf(why, n, "%s", msg);
	return 1;
}

static int getu(const cJSON* o, const char* k, uint64_t* v) {
	if (!o) return 0;
	const cJSON* n = cJSON_GetObjectItemCaseSensitive(o, k);
	if (!cJSON_IsNumber(n) || n->valuedouble < 0) return 0;
	*v = (uint64_t) n->valuedouble;
	return 1;
}

static int rd32(const uint8_t* m, uint64_t sz, uint64_t off, uint64_t* v) {
	if (off > sz || sz - off < 4) return 0;
	*v = le32(m + off);
	return 1;
}

static size_t home(uint32_t addr, size_t mask) {
	return (size_t) (((uint64_t) addr * 0x9E3779B97F4A7C15ull) >> 32) & mask;
}

static slot* find(slot* t, size_t mask, uint32_t addr) {
	size_t h = home(addr, mask);
	for (size_t k = 0; k <= mask; k++, h = (h + 1) & mask) {
		slot* s = &t[h];
		if (s->state == 0) return NULL;
		if (s->state == 1 && s->addr == addr) return s;
	}
	return NULL;
}

static slot* insert(slot* t, size_t mask, uint32_t addr) {
	for (size_t h = home(addr, mask);; h = (h + 1) & mask) {
		slot* s = &t[h];
		if (s->state != 1) {
			s->addr = addr;
			s->state = 1;
			return s;
		}
	}
}

// replays the first upto events; returns the anomaly count (same rules as p4 d13)
static size_t replay(const uint8_t* recs, uint32_t upto, slot* t, size_t mask) {
	size_t anomalies = 0;
	for (uint32_t i = 0; i < upto; i++) {
		const uint8_t* r = recs + (size_t) i * LEDGER_REC;
		uint32_t kind = le32(r), addr = le32(r + 4), usable = le32(r + 12);
		if (kind == LEDGER_FREE || kind == LEDGER_REALLOC_OUT) {
			slot* s = find(t, mask, addr);
			if (!s) {
				anomalies++;
				continue;
			}
			if (s->usable != usable) anomalies++;
			s->state = 2;
		}
		else if (kind == LEDGER_UNSUPPORTED) {
			anomalies++;
		}
		else {
			slot* s = find(t, mask, addr);
			if (s) {
				anomalies++;
				s->usable = usable;
			}
			else {
				s = insert(t, mask, addr);
				s->usable = usable;
			}
		}
	}
	return anomalies;
}

// the live blocks at a boundary, sorted by address; the caller frees out->v
static int live_set(const uint8_t* recs, uint32_t upto, alset* out, size_t* anomalies) {
	size_t cap = 16;
	while (cap < 2 * (size_t) upto + 16) cap <<= 1;
	slot* t = calloc(cap, sizeof *t);
	if (!t) return DM_ENOMEM;
	*anomalies = replay(recs, upto, t, cap - 1);
	size_t n = 0;
	for (size_t h = 0; h < cap; h++) n += t[h].state == 1;
	alloc* v = malloc((n ? n : 1) * sizeof *v);
	if (!v) {
		free(t);
		return DM_ENOMEM;
	}
	size_t k = 0;
	for (size_t h = 0; h < cap; h++) {
		if (t[h].state != 1) continue;
		v[k].addr = t[h].addr;
		v[k].usable = t[h].usable;
		k++;
	}
	free(t);
	qsort(v, k, sizeof *v, cmp_alloc);
	out->v = v;
	out->n = k;
	return DM_OK;
}

static int load_ledger(const char* path, dm_buf* b, uint32_t* count, dm_error* e) {
	if (dm_read_file(path, b, 1u << 30, e) != DM_OK) return 1;
	if (b->n < LEDGER_HDR || le32(b->p) != LEDGER_MAGIC || le32(b->p + 8) != LEDGER_REC) return 1;
	*count = le32(b->p + 12);
	return b->n < LEDGER_HDR + (uint64_t) *count * LEDGER_REC;
}

static int load_live(
	const char* lp, uint64_t events, alset* out, size_t* anom, char* why, size_t whyn
) {
	dm_buf lb = {0};
	uint32_t count = 0;
	dm_error e = {0};
	if (load_ledger(lp, &lb, &count, &e)) {
		dm_buf_free(&lb);
		return fail(why, whyn, "ledger is not a valid CFWL file");
	}
	if (events > count) {
		dm_buf_free(&lb);
		return fail(why, whyn, "ledger is shorter than the boundary's events");
	}
	int rc = live_set(lb.p + LEDGER_HDR, (uint32_t) events, out, anom);
	dm_buf_free(&lb);
	return rc ? fail(why, whyn, "out of memory for the live set") : 0;
}

static int parse_manifest(const cJSON* j, row* r, char* why, size_t whyn) {
	uint64_t man_events = 0;
	const cJSON* lay = cJSON_GetObjectItemCaseSensitive(j, "layout");
	const cJSON* pk = cJSON_GetObjectItemCaseSensitive(j, "peak");
	const cJSON* cf = cJSON_GetObjectItemCaseSensitive(j, "checks_failed");
	const cJSON* chain = cJSON_GetObjectItemCaseSensitive(j, "chain");
	if (cJSON_IsArray(cf) && cJSON_GetArraySize(cf) > 0)
		return fail(why, whyn, "manifest checks failed");
	if (!cJSON_IsString(chain) || !chain->valuestring)
		return fail(why, whyn, "manifest has no chain");
	if (!getu(j, "memory_bytes", &r->mem) || !getu(j, "heap_base", &r->heap_base) ||
		!getu(j, "brk", &r->brk) || !getu(j, "stack_hi", &r->stack_hi) ||
		!getu(j, "mstate", &r->mstate) || !getu(j, "live_bytes", &r->man_live_bytes) ||
		!getu(j, "events", &man_events) || !getu(lay, "data_end", &r->data_end) ||
		!getu(lay, "off_top", &r->off_top) || !getu(lay, "off_topsize", &r->off_topsize) ||
		!getu(lay, "off_seg", &r->off_seg) || !getu(lay, "sizeof_mstate", &r->sizeof_mstate) ||
		!getu(lay, "chunk_overhead", &r->chunk_overhead))
		return fail(why, whyn, "manifest lacks a field");
	if (r->mem == 0 || r->mem % PAGE)
		return fail(why, whyn, "memory size is not whole 64 KiB pages");
	if (r->peak) {
		uint64_t ci = 0;
		if (!cJSON_IsObject(pk) || !getu(pk, "copy_index", &ci))
			return fail(why, whyn, "manifest has no peak copy");
		r->events = ci + 1;
	}
	else {
		r->events = man_events;
	}
	r->has_peak = cJSON_IsObject(pk);
	snprintf(r->chain, sizeof r->chain, "%s", chain->valuestring);
	return 0;
}

// reads the allocator words and the image's own consistency facts; fills the restore fields.
// a peak copy has no break of its own in the manifest, so its break is the segment end.
static int read_state(row* r, const uint8_t* m, uint64_t sz, char* why, size_t whyn) {
	uint64_t top = 0, topsize = 0, seg_base = 0, seg_size = 0, foot = 0, maxf = 0, top_head = 0;
	uint64_t fence = 0;
	if (r->mstate + r->sizeof_mstate > sz) return fail(why, whyn, "mstate lies outside the image");
	if (!rd32(m, sz, r->mstate + r->off_top, &top) ||
		!rd32(m, sz, r->mstate + r->off_topsize, &topsize) ||
		!rd32(m, sz, r->mstate + r->off_seg, &seg_base) ||
		!rd32(m, sz, r->mstate + r->off_seg + 4, &seg_size) ||
		!rd32(m, sz, r->mstate + OFF_FOOTPRINT, &foot) ||
		!rd32(m, sz, r->mstate + OFF_MAX_FOOTPRINT, &maxf))
		return fail(why, whyn, "allocator words lie outside the image");
	if (r->peak) r->brk = seg_base + seg_size;
	if (r->brk < FENCE || r->brk > sz) return fail(why, whyn, "brk lies outside the image");
	if (!rd32(m, sz, top + 4, &top_head) || !rd32(m, sz, r->brk - FENCE_HEAD_OFF, &fence))
		return fail(why, whyn, "chunk header lies outside the image");
	r->top = top;
	r->topsize = topsize;
	r->seg_base = seg_base;
	r->seg_size = seg_size;
	r->footprint = foot;
	r->max_footprint = maxf;
	r->top_head = top_head;
	r->fence_head = fence;
	return 0;
}

static uint64_t max64(uint64_t a, uint64_t b) {
	return a > b ? a : b;
}

// the chunk's end: the ledger's usable size is the chunk less its overhead, the chunk starts at
// addr - 8
static uint64_t chunk_end(const alloc* a, uint64_t overhead) {
	uint64_t end = (uint64_t) a->addr + a->usable;
	return end > overhead ? end - overhead : end;
}

// the floor, the top-chunk bound, the restore target and the consistency bits
static void compute(row* r) {
	r->mstate_end = r->mstate + r->sizeof_mstate;
	r->floor_h = max64(max64(r->data_end, r->stack_hi), max64(r->live_end, r->mstate_end));
	r->trailing = r->mem > r->floor_h ? r->mem - r->floor_h : 0;
	r->top_need = r->top + FENCE + MIN_CHUNK;
	r->top_bound = r->top_need > r->floor_h;
	uint64_t need = max64(r->floor_h, r->top_need);
	uint64_t target = (need + PAGE - 1) / PAGE * PAGE;
	if (target < r->mem) {
		r->target = target;
		r->reduction = r->mem - target;
	}
	else {
		r->target = r->mem;
		r->reduction = 0;
	}
	uint32_t c = 0;
	c |= (uint32_t) (r->seg_base == r->heap_base) << 0;
	c |= (uint32_t) (r->seg_base + r->seg_size == r->brk) << 1;
	c |= (uint32_t) (r->top + r->topsize + FENCE == r->brk) << 2;
	c |= (uint32_t) (r->top_head == (r->topsize | 1)) << 3;
	c |= (uint32_t) (r->footprint == r->seg_size) << 4;
	c |= (uint32_t) (r->fence_head == FENCE) << 5;
	c |= (uint32_t) (r->live_end <= r->top) << 6;
	r->checks = c;
	r->consistent = c == 0x7f;
}

// one boundary (or peak copy) from its manifest, ledger and image; returns 1 with why on a skip
static int load_row(
	const char* dir, const char* dname, const char* stem, int peak, row* r, char* why, size_t whyn
) {
	memset(r, 0, sizeof *r);
	r->peak = peak;
	r->seq = (uint32_t) strtoul(stem, NULL, 10);
	snprintf(r->dname, sizeof r->dname, "%s", dname);
	snprintf(r->stem, sizeof r->stem, "%s", stem);
	snprintf(r->site, sizeof r->site, "%.*s", (int) strcspn(dname, "-"), dname);
	snprintf(r->mem_path, sizeof r->mem_path, "%s/%s%s", dir, stem, peak ? ".peak.mem" : ".mem");
	char mp[PATH_MAX], lp[PATH_MAX];
	snprintf(mp, sizeof mp, "%s/%s.manifest.json", dir, stem);
	snprintf(lp, sizeof lp, "%s/%s.ledger.bin", dir, stem);
	snprintf(r->led_path, sizeof r->led_path, "%s", lp);

	dm_error e = {0};
	dm_buf mb = {0};
	if (dm_read_file(mp, &mb, 1u << 20, &e) != DM_OK) {
		dm_buf_free(&mb);
		return fail(why, whyn, "manifest unreadable");
	}
	dm_buf_put(&mb, "", 1);
	cJSON* j = cJSON_Parse((const char*) mb.p);
	dm_buf_free(&mb);
	if (!j || !cJSON_IsObject(j)) {
		cJSON_Delete(j);
		return fail(why, whyn, "manifest is not a JSON object");
	}
	int rc = parse_manifest(j, r, why, whyn);
	cJSON_Delete(j);
	if (rc) return 1;

	alset live = {0};
	size_t anom = 0;
	if (load_live(lp, r->events, &live, &anom, why, whyn)) return 1;
	r->anomalies = anom;
	if (anom) {
		free(live.v);
		return fail(why, whyn, "ledger replay has anomalies");
	}
	uint64_t bytes = 0, end = 0;
	for (size_t i = 0; i < live.n; i++) {
		bytes += live.v[i].usable;
		end = max64(end, chunk_end(&live.v[i], r->chunk_overhead));
	}
	r->live_n = live.n;
	r->live_bytes = bytes;
	r->live_end = end;
	r->live_agree = !peak && bytes == r->man_live_bytes;
	free(live.v);

	dm_buf mm = {0};
	if (dm_read_file(r->mem_path, &mm, 1u << 28, &e) != DM_OK) {
		dm_buf_free(&mm);
		return fail(why, whyn, "memory image unreadable");
	}
	if (peak) {
		// the spare buffer holds the memory as it was at the copy
		if (mm.n == 0 || mm.n % PAGE) {
			dm_buf_free(&mm);
			return fail(why, whyn, "peak copy is not whole 64 KiB pages");
		}
		r->mem = mm.n;
	}
	else if (mm.n != r->mem) {
		dm_buf_free(&mm);
		return fail(why, whyn, "memory image size differs from the manifest");
	}
	rc = read_state(r, mm.p, mm.n, why, whyn);
	dm_buf_free(&mm);
	if (rc) return 1;
	compute(r);
	return 0;
}

static int acc_row(acc* a, const row* r) {
	if (a->n == a->cap) {
		size_t nc = a->cap ? a->cap * 2 : 64;
		row* g = realloc(a->rows, nc * sizeof *g);
		if (!g) return DM_ENOMEM;
		a->rows = g;
		a->cap = nc;
	}
	a->rows[a->n++] = *r;
	return DM_OK;
}

static int acc_skip(acc* a, const char* name, const char* why) {
	if (a->ns == a->sc) {
		size_t nc = a->sc ? a->sc * 2 : 16;
		char** g = realloc(a->skips, nc * sizeof *g);
		if (!g) return DM_ENOMEM;
		a->skips = g;
		a->sc = nc;
	}
	size_t len = strlen(name) + strlen(why) + 4;
	char* s = malloc(len);
	if (!s) return DM_ENOMEM;
	snprintf(s, len, "%s: %s", name, why);
	a->skips[a->ns++] = s;
	return DM_OK;
}

static int in_scope(const char* dname) {
	return !strncmp(dname, "drupal-", 7) || !strncmp(dname, "thunder-", 8) ||
		   !strncmp(dname, "varbase-", 8);
}

static int excluded(const dm_p4_extent_opts* o, const char* key) {
	for (int i = 0; i < o->nexcl; i++)
		if (!strcmp(o->excl[i], key)) return 1;
	return 0;
}

static int process_dir(const char* dir, const dm_p4_extent_opts* o, acc* a) {
	char clean[PATH_MAX];
	snprintf(clean, sizeof clean, "%s", dir);
	size_t cl = strlen(clean);
	while (cl > 1 && clean[cl - 1] == '/') clean[--cl] = 0;
	const char* base = strrchr(clean, '/');
	base = base ? base + 1 : clean;
	if (!in_scope(base)) return acc_skip(a, base, "out of scope") == DM_OK ? 0 : 1;

	DIR* d = opendir(clean);
	if (!d) {
		fprintf(stderr, "p4 extent: cannot open %s\n", clean);
		return 1;
	}
	char** names = NULL;
	size_t nn = 0, cap = 0;
	struct dirent* de;
	while ((de = readdir(d)) != NULL) {
		if (!has_suffix(de->d_name, ".manifest.json")) continue;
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
		size_t stem = strlen(de->d_name) - strlen(".manifest.json");
		names[nn] = malloc(stem + 1);
		if (!names[nn]) {
			closedir(d);
			return 1;
		}
		memcpy(names[nn], de->d_name, stem);
		names[nn][stem] = 0;
		nn++;
	}
	closedir(d);
	qsort(names, nn, sizeof *names, cmp_str);

	for (size_t i = 0; i < nn; i++) {
		char key[300];
		snprintf(key, sizeof key, "%s/%s", base, names[i]);
		if (excluded(o, key)) {
			acc_skip(a, key, "excluded by --exclude");
			continue;
		}
		row r;
		char why[256] = "";
		if (load_row(clean, base, names[i], 0, &r, why, sizeof why)) {
			acc_skip(a, key, why);
			continue;
		}
		acc_row(a, &r);
		if (r.has_peak) {
			row p;
			if (load_row(clean, base, names[i], 1, &p, why, sizeof why))
				acc_skip(a, key, why);
			else
				acc_row(a, &p);
		}
	}
	for (size_t i = 0; i < nn; i++) free(names[i]);
	free(names);
	return 0;
}

// the persistent extent: blocks live at this boundary and at the next boundary of the same chain
static void persistence(acc* a) {
	for (size_t i = 0; i + 1 < a->n; i++) {
		row *x = &a->rows[i], *y = &a->rows[i + 1];
		if (x->peak || y->peak || strcmp(x->dname, y->dname) || strcmp(x->chain, y->chain))
			continue;
		alset A = {0}, B = {0};
		size_t anom = 0;
		char why[256] = "";
		if (load_live(x->led_path, x->events, &A, &anom, why, sizeof why) ||
			load_live(y->led_path, y->events, &B, &anom, why, sizeof why)) {
			char key[300];
			snprintf(key, sizeof key, "%s/%s", x->dname, x->stem);
			acc_skip(a, key, why);
			continue;
		}
		size_t p = 0, q = 0;
		uint64_t bytes = 0, end = 0, cnt = 0;
		while (p < A.n && q < B.n) {
			if (A.v[p].addr < B.v[q].addr) {
				p++;
			}
			else if (A.v[p].addr > B.v[q].addr) {
				q++;
			}
			else {
				if (A.v[p].usable == B.v[q].usable) {
					bytes += A.v[p].usable;
					cnt++;
					end = max64(end, chunk_end(&A.v[p], x->chunk_overhead));
				}
				p++;
				q++;
			}
		}
		free(A.v);
		free(B.v);
		x->has_next = 1;
		x->pers_n = cnt;
		x->pers_bytes = bytes;
		x->pers_end = end;
	}
}

static cJSON* row_json(const row* r) {
	cJSON* o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "dir", r->dname);
	cJSON_AddStringToObject(o, "stem", r->stem);
	cJSON_AddStringToObject(o, "site", r->site);
	cJSON_AddStringToObject(o, "chain", r->chain);
	cJSON_AddBoolToObject(o, "peak", r->peak);
	cJSON_AddNumberToObject(o, "events", (double) r->events);
	cJSON_AddNumberToObject(o, "memory_bytes", (double) r->mem);
	cJSON_AddNumberToObject(o, "memory_pages", (double) (r->mem / PAGE));
	cJSON_AddNumberToObject(o, "heap_base", (double) r->heap_base);
	cJSON_AddNumberToObject(o, "brk", (double) r->brk);
	cJSON_AddNumberToObject(o, "data_end", (double) r->data_end);
	cJSON_AddNumberToObject(o, "stack_hi", (double) r->stack_hi);
	cJSON_AddNumberToObject(o, "mstate", (double) r->mstate);
	cJSON_AddNumberToObject(o, "mstate_end", (double) r->mstate_end);
	cJSON_AddNumberToObject(o, "top", (double) r->top);
	cJSON_AddNumberToObject(o, "topsize", (double) r->topsize);
	cJSON_AddNumberToObject(o, "seg_base", (double) r->seg_base);
	cJSON_AddNumberToObject(o, "seg_size", (double) r->seg_size);
	cJSON_AddNumberToObject(o, "footprint", (double) r->footprint);
	cJSON_AddNumberToObject(o, "max_footprint", (double) r->max_footprint);
	cJSON_AddNumberToObject(o, "live_n", (double) r->live_n);
	cJSON_AddNumberToObject(o, "live_bytes", (double) r->live_bytes);
	cJSON_AddNumberToObject(o, "manifest_live_bytes", (double) r->man_live_bytes);
	cJSON_AddBoolToObject(o, "live_bytes_agree", r->live_agree);
	cJSON_AddNumberToObject(o, "live_end", (double) r->live_end);
	cJSON_AddNumberToObject(o, "floor_bytes", (double) r->floor_h);
	cJSON_AddNumberToObject(o, "trailing_free_bytes", (double) r->trailing);
	cJSON_AddNumberToObject(o, "top_need_bytes", (double) r->top_need);
	cJSON_AddBoolToObject(o, "top_bound", r->top_bound);
	cJSON_AddNumberToObject(o, "target_bytes", (double) r->target);
	cJSON_AddNumberToObject(o, "target_pages", (double) (r->target / PAGE));
	cJSON_AddNumberToObject(o, "reduction_bytes", (double) r->reduction);
	cJSON_AddBoolToObject(o, "consistent", r->consistent);
	cJSON_AddNumberToObject(o, "checks", (double) r->checks);
	if (r->has_next) {
		cJSON* p = cJSON_AddObjectToObject(o, "persistent");
		cJSON_AddNumberToObject(p, "n", (double) r->pers_n);
		cJSON_AddNumberToObject(p, "bytes", (double) r->pers_bytes);
		cJSON_AddNumberToObject(p, "end", (double) r->pers_end);
	}
	else {
		cJSON_AddNullToObject(o, "persistent");
	}
	return o;
}

static double median_of(const double* v, size_t n) {
	return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

static void add_stat(cJSON* o, const char* k, double* v, size_t n) {
	if (!n) {
		cJSON_AddNullToObject(o, k);
		return;
	}
	qsort(v, n, sizeof *v, cmp_double);
	cJSON* s = cJSON_AddObjectToObject(o, k);
	cJSON_AddNumberToObject(s, "median", median_of(v, n));
	cJSON_AddNumberToObject(s, "max", v[n - 1]);
}

// one group of non-peak rows; by_site picks rows by site, else by dir name
static void group_line(const acc* a, const char* label, int by_site, cJSON* arr, dm_buf* txt) {
	double* red = malloc((a->n ? a->n : 1) * sizeof *red);
	double* tr = malloc((a->n ? a->n : 1) * sizeof *tr);
	double* pe = malloc((a->n ? a->n : 1) * sizeof *pe);
	if (!red || !tr || !pe) {
		free(red);
		free(tr);
		free(pe);
		return;
	}
	size_t n = 0, np = 0, cons = 0, tb = 0;
	for (size_t i = 0; i < a->n; i++) {
		const row* r = &a->rows[i];
		if (r->peak || strcmp(by_site ? r->site : r->dname, label)) continue;
		red[n] = r->reduction / MIB;
		tr[n] = r->trailing / MIB;
		n++;
		cons += r->consistent;
		tb += r->top_bound;
		if (r->has_next) pe[np++] = r->pers_bytes / MIB;
	}
	cJSON* o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "group", label);
	cJSON_AddNumberToObject(o, "n", (double) n);
	cJSON_AddNumberToObject(o, "consistent", (double) cons);
	cJSON_AddNumberToObject(o, "top_bound", (double) tb);
	add_stat(o, "reduction_mib", red, n);
	add_stat(o, "trailing_mib", tr, n);
	add_stat(o, "persistent_mib", pe, np);
	cJSON_AddItemToArray(arr, o);
	if (n) {
		qsort(red, n, sizeof *red, cmp_double);
		qsort(tr, n, sizeof *tr, cmp_double);
		dm_buf_printf(
			txt,
			"%-26s n=%3zu consistent=%3zu top_bound=%3zu reduction MiB median %7.2f "
			"max %7.2f trailing MiB median %7.2f max %7.2f\n",
			label, n, cons, tb, median_of(red, n), red[n - 1], median_of(tr, n), tr[n - 1]
		);
	}
	free(red);
	free(tr);
	free(pe);
}

static cJSON* recipe_json(const row* r) {
	cJSON* o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "dir", r->dname);
	cJSON_AddStringToObject(o, "stem", r->stem);
	cJSON_AddStringToObject(o, "chain", r->chain);
	cJSON_AddStringToObject(o, "site", r->site);
	cJSON_AddBoolToObject(
		o, "d18_valid", !strcmp(r->site, "drupal") || !strcmp(r->site, "thunder")
	);
	cJSON_AddNumberToObject(o, "memory_bytes", (double) r->mem);
	cJSON_AddNumberToObject(o, "target_bytes", (double) r->target);
	cJSON_AddNumberToObject(o, "target_pages", (double) (r->target / PAGE));
	cJSON_AddNumberToObject(o, "mstate", (double) r->mstate);
	uint64_t top_size = r->target - FENCE - r->top;
	cJSON* patch = cJSON_AddArrayToObject(o, "patch");
	cJSON* p;
	p = cJSON_CreateObject();
	cJSON_AddStringToObject(p, "field", "topsize");
	cJSON_AddNumberToObject(p, "addr", (double) (r->mstate + r->off_topsize));
	cJSON_AddNumberToObject(p, "old", (double) r->topsize);
	cJSON_AddNumberToObject(p, "new", (double) top_size);
	cJSON_AddItemToArray(patch, p);
	p = cJSON_CreateObject();
	cJSON_AddStringToObject(p, "field", "footprint");
	cJSON_AddNumberToObject(p, "addr", (double) (r->mstate + OFF_FOOTPRINT));
	cJSON_AddNumberToObject(p, "old", (double) r->footprint);
	cJSON_AddNumberToObject(p, "new", (double) (r->target - r->seg_base));
	cJSON_AddItemToArray(patch, p);
	p = cJSON_CreateObject();
	cJSON_AddStringToObject(p, "field", "seg.size");
	cJSON_AddNumberToObject(p, "addr", (double) (r->mstate + r->off_seg + 4));
	cJSON_AddNumberToObject(p, "old", (double) r->seg_size);
	cJSON_AddNumberToObject(p, "new", (double) (r->target - r->seg_base));
	cJSON_AddItemToArray(patch, p);
	p = cJSON_CreateObject();
	cJSON_AddStringToObject(p, "field", "top.head");
	cJSON_AddNumberToObject(p, "addr", (double) (r->top + 4));
	cJSON_AddNumberToObject(p, "old", (double) r->top_head);
	cJSON_AddNumberToObject(p, "new", (double) (top_size | 1));
	cJSON_AddItemToArray(patch, p);
	cJSON* fence = cJSON_AddObjectToObject(o, "fence");
	cJSON_AddNumberToObject(fence, "zero_from", (double) (r->target - FENCE));
	cJSON_AddNumberToObject(fence, "zero_to", (double) r->target);
	cJSON_AddNumberToObject(fence, "write_u32_at", (double) (r->target - FENCE_HEAD_OFF));
	cJSON_AddNumberToObject(fence, "write_u32_value", FENCE);
	cJSON* sbrk = cJSON_AddObjectToObject(o, "sbrk");
	cJSON_AddNumberToObject(sbrk, "old", (double) r->brk);
	cJSON_AddNumberToObject(sbrk, "new", (double) r->target);
	cJSON_AddStringToObject(sbrk, "note", "outside mstate; the restore locates the sbrk word");
	return o;
}

static int write_text(const char* path, const dm_buf* b, dm_error* e) {
	return dm_write_file(path, b->p ? b->p : (const uint8_t*) "", b->n, e);
}

static int write_outputs(const acc* a, const dm_p4_extent_opts* o, dm_error* e) {
	cJSON* root = cJSON_CreateObject();
	cJSON_AddStringToObject(root, "regime", REGIME);
	cJSON_AddStringToObject(root, "population", POPULATION);
	cJSON_AddStringToObject(root, "check_bits", CHECK_BITS);
	cJSON_AddStringToObject(
		root, "peak_note",
		"a peak copy's memory_bytes is the copy's size, and "
		"its brk is the segment end (the manifest's brk is the end-of-request value), so bit1 "
		"is not independent for peaks"
	);
	cJSON* sk = cJSON_AddArrayToObject(root, "skipped");
	for (size_t i = 0; i < a->ns; i++) cJSON_AddItemToArray(sk, cJSON_CreateString(a->skips[i]));
	cJSON* snaps = cJSON_AddArrayToObject(root, "snapshots");
	cJSON* peaks = cJSON_AddArrayToObject(root, "peaks");
	size_t npk = 0, nsn = 0;
	for (size_t i = 0; i < a->n; i++) {
		cJSON_AddItemToArray(a->rows[i].peak ? peaks : snaps, row_json(&a->rows[i]));
		if (a->rows[i].peak)
			npk++;
		else
			nsn++;
	}
	cJSON* agg = cJSON_AddObjectToObject(root, "aggregates");
	cJSON* bysite = cJSON_AddArrayToObject(agg, "by_site");
	cJSON* byclass = cJSON_AddArrayToObject(agg, "by_class");
	dm_buf txt = {0};
	dm_buf_printf(
		&txt, "p4 extent: %zu boundary snapshots, %zu peak copies, %zu skipped\n", nsn, npk, a->ns
	);
	dm_buf_printf(&txt, "%s\n", REGIME);
	dm_buf_printf(&txt, "by site (boundary snapshots):\n");
	for (int s = 0; s < NSITES; s++) group_line(a, sites[s], 1, bysite, &txt);
	dm_buf_printf(&txt, "by workload dir (boundary snapshots):\n");
	char* seen[512];
	size_t nseen = 0;
	for (size_t i = 0; i < a->n && nseen < 512; i++) {
		const row* r = &a->rows[i];
		if (r->peak) continue;
		int dup = 0;
		for (size_t k = 0; k < nseen; k++) dup |= !strcmp(seen[k], r->dname);
		if (dup) continue;
		seen[nseen++] = (char*) r->dname;
		group_line(a, r->dname, 0, byclass, &txt);
	}
	dm_buf_printf(&txt, "skipped:\n");
	for (size_t i = 0; i < a->ns; i++) dm_buf_printf(&txt, "  %s\n", a->skips[i]);

	cJSON* pk_agg = cJSON_AddObjectToObject(agg, "peaks");
	double* pr = malloc((npk ? npk : 1) * sizeof *pr);
	size_t np = 0;
	for (size_t i = 0; pr && i < a->n; i++)
		if (a->rows[i].peak) pr[np++] = a->rows[i].reduction / MIB;
	add_stat(pk_agg, "reduction_mib", pr, np);
	free(pr);

	char* txt_out = cJSON_Print(root);
	if (!txt_out) {
		cJSON_Delete(root);
		dm_buf_free(&txt);
		return dm_err_set(e, DM_ENOMEM, "extent: out of memory");
	}
	int rc = dm_write_file(o->out, txt_out, strlen(txt_out), e) != DM_OK;
	free(txt_out);
	cJSON_Delete(root);
	if (!rc && write_text(o->summary, &txt, e) != DM_OK) rc = 1;
	dm_buf_free(&txt);

	cJSON* rec = cJSON_CreateObject();
	cJSON_AddStringToObject(rec, "regime", REGIME);
	cJSON_AddStringToObject(rec, "check_bits", CHECK_BITS);
	cJSON_AddStringToObject(
		rec, "note",
		"target is the minimum page count at or above the "
		"highest indispensable address that keeps the dlmalloc top chunk, its fencepost and "
		"the segment record consistent; d18_valid false marks sites whose worker drops the "
		"interpreter per request (varbase)"
	);
	cJSON* arr = cJSON_AddArrayToObject(rec, "recipes");
	for (size_t i = 0; i < a->n; i++) {
		const row* r = &a->rows[i];
		if (r->peak || !r->reduction) continue;
		cJSON_AddItemToArray(arr, recipe_json(r));
	}
	char* rtxt = cJSON_Print(rec);
	if (!rtxt) {
		cJSON_Delete(rec);
		return dm_err_set(e, DM_ENOMEM, "extent: out of memory");
	}
	if (!rc && dm_write_file(o->recipes, rtxt, strlen(rtxt), e) != DM_OK) rc = 1;
	free(rtxt);
	cJSON_Delete(rec);

	dm_buf bl = {0};
	for (int k = 0; k < NBATCH; k++) {
		for (size_t i = 0; i < a->n; i++) {
			const row* r = &a->rows[i];
			if (r->peak || strcmp(r->dname, batch_dirs[k])) continue;
			dm_buf_printf(&bl, "%s/%s.mem\n", r->dname, r->stem);
			break;
		}
	}
	if (!rc && write_text(o->batch, &bl, e) != DM_OK) rc = 1;
	dm_buf_free(&bl);
	return rc ? DM_EIO : DM_OK;
}

int dm_p4_extent(const dm_p4_extent_opts* o, dm_error* err) {
	acc a = {0};
	for (int i = 0; i < o->nd; i++) {
		if (process_dir(o->dirs[i], o, &a)) {
			free(a.rows);
			return dm_err_set(err, DM_EIO, "extent: cannot read %s", o->dirs[i]);
		}
	}
	qsort(a.rows, a.n, sizeof *a.rows, cmp_row);
	persistence(&a);
	int rc = write_outputs(&a, o, err);
	for (size_t i = 0; i < a.ns; i++) free(a.skips[i]);
	free(a.skips);
	free(a.rows);
	return rc;
}

// derived p4 extent <chain-dir>... --out <json> --summary <txt> --recipes <json> --batch <list>
int dm_p4_extent_main(int argc, char** argv) {
	dm_p4_extent_opts o = {0};
	const char *dirs[256], *excl[MAX_EXCL];
	for (int i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--out") && i + 1 < argc)
			o.out = argv[++i];
		else if (!strcmp(argv[i], "--summary") && i + 1 < argc)
			o.summary = argv[++i];
		else if (!strcmp(argv[i], "--recipes") && i + 1 < argc)
			o.recipes = argv[++i];
		else if (!strcmp(argv[i], "--batch") && i + 1 < argc)
			o.batch = argv[++i];
		else if (!strcmp(argv[i], "--exclude") && i + 1 < argc) {
			if (o.nexcl == MAX_EXCL) {
				fprintf(stderr, "p4 extent: more than %d excludes\n", MAX_EXCL);
				return 1;
			}
			excl[o.nexcl++] = argv[++i];
		}
		else if (o.nd < 256)
			dirs[o.nd++] = argv[i];
		else {
			fprintf(stderr, "p4 extent: more than 256 chain dirs\n");
			return 1;
		}
	}
	if (!o.out || !o.summary || !o.recipes || !o.batch || o.nd == 0) {
		fprintf(
			stderr, "usage: derived p4 extent <chain-dir>... --out <json> --summary <txt> "
					"--recipes <json> --batch <list> [--exclude <dir/stem>]...\n"
		);
		return 1;
	}
	o.dirs = dirs;
	o.excl = excl;
	dm_error e = {0};
	int rc = dm_p4_extent(&o, &e);
	if (rc) fprintf(stderr, "p4 extent: %s\n", e.msg);
	return rc;
}
