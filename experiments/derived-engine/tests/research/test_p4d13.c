#include "../../src/research/p4d13.h"
#include "../../vendor/cjson/cJSON.h"
#include "core_test.h"

static char root[600];

#define CHECKF(c, ...)                                                                             \
	do {                                                                                           \
		t_n++;                                                                                     \
		if (!(c)) {                                                                                \
			t_f++;                                                                                 \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                   \
			fprintf(stderr, __VA_ARGS__);                                                          \
			fputc('\n', stderr);                                                                   \
		}                                                                                          \
	} while (0)

// a 64 KiB image: a dlmalloc-shaped chain of 1 KiB chunks from 4 KiB to the end
#define HB 4096u
#define MEMN 65536u
#define CHUNK 1024u
#define NCH ((MEMN - HB) / CHUNK)
#define LEDGER_EVENTS_MAX (2 * NCH)

static void put32(uint8_t* b, size_t off, uint32_t v) {
	for (int j = 0; j < 4; j++) b[off + j] = (uint8_t) (v >> (8 * j));
}

// the ledger's truth: a chunk is live when it is in use and not the planted one
static int in_use(int k) {
	return k % 3 != 0;
}

// the heap's own view: the planted chunk reads as free, with its neighbour's header and footer to
// match
static void build_heap(uint8_t* img, int planted) {
	memset(img, 0, MEMN);
	for (int k = 0; k < (int) NCH; k++) {
		uint32_t c = HB + (uint32_t) k * CHUNK;
		int cin = in_use(k) && k != planted;
		int pin = k == 0 ? 1 : in_use(k - 1) && k - 1 != planted;
		put32(img, c + 4, CHUNK | (uint32_t) pin | (uint32_t) cin << 1);
		put32(img, c, !pin && k > 0 ? CHUNK : 0xdead0000u | (uint32_t) k);
		if (cin) memset(img + c + 8, 0x5a, CHUNK - 8);
	}
}

// ledger.bin: an alloc per live chunk; a dead chunk gets an alloc and a free, which must leave
// nothing live
static uint32_t build_ledger(uint8_t* out) {
	uint32_t n = 0;
	uint8_t* ev = out + 16;
	for (int k = 0; k < (int) NCH; k++) {
		uint32_t c = HB + (uint32_t) k * CHUNK;
		uint8_t* r = ev + (size_t) n * 20;
		put32(r, 0, 1);
		put32(r, 4, c + 8);
		put32(r, 8, CHUNK - 4);
		put32(r, 12, CHUNK - 4);
		n++;
		if (!in_use(k)) {
			r = ev + (size_t) n * 20;
			put32(r, 0, 2);
			put32(r, 4, c + 8);
			put32(r, 8, CHUNK - 4);
			put32(r, 12, CHUNK - 4);
			n++;
		}
	}
	put32(out, 0, 0x4c574643u);
	put32(out, 4, 1);
	put32(out, 8, 20);
	put32(out, 12, n);
	return n;
}

static void write_bytes(const char* path, const void* p, size_t n) {
	dm_error e = {0};
	CHECKF(dm_write_file(path, p, n, &e) == DM_OK, "write %s", path);
}

static void make_capture(const char* dir, int planted) {
	char p[800];
	mkdir(dir, 0755);
	static uint8_t img[MEMN], ledger[16 + LEDGER_EVENTS_MAX * 20];
	build_heap(img, planted);
	snprintf(p, sizeof p, "%s/0000-boot.mem", dir);
	write_bytes(p, img, MEMN);
	snprintf(p, sizeof p, "%s/0001-bare.mem", dir);
	write_bytes(p, img, MEMN);
	uint32_t n = build_ledger(ledger);
	snprintf(p, sizeof p, "%s/0000-boot.ledger.bin", dir);
	write_bytes(p, ledger, 16 + (size_t) n * 20);
	char mf[300];
	snprintf(
		mf, sizeof mf,
		"{\"heap_base\": %u, \"brk\": %u, \"stack_lo\": 0, \"stack_hi\": %u, \"mstate\": 4200,"
		" \"malloc_alignment\": 8, \"events\": %u}\n",
		HB, MEMN, HB, n
	);
	snprintf(p, sizeof p, "%s/0000-boot.manifest.json", dir);
	write_bytes(p, mf, strlen(mf));
}

static cJSON* load_json(const char* path) {
	dm_buf b = {0};
	dm_error e = {0};
	if (dm_read_file(path, &b, 1u << 20, &e) != DM_OK) {
		dm_buf_free(&b);
		return NULL;
	}
	dm_buf_put(&b, "", 1);
	cJSON* j = cJSON_Parse((const char*) b.p);
	dm_buf_free(&b);
	return j;
}

static double num(const cJSON* o, const char* k) {
	const cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
	return cJSON_IsNumber(v) ? v->valuedouble : -1;
}

static int flag(const cJSON* o, const char* k) {
	return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, k));
}

// runs the check on one capture directory; returns the parsed JSON, or NULL
static cJSON* check_dir(const char* dir, const char* out) {
	const char* dirs[1] = {dir};
	dm_error e = {0};
	CHECKF(dm_p4_d13(dirs, 1, NULL, NULL, out, &e) == 0, "d13 run: %s", e.msg);
	return load_json(out);
}

// a matching heap passes in both modes; one planted false-dead chunk fails in both
static void test_d13(void) {
	char match[700], planted[700], out[700];
	snprintf(match, sizeof match, "%s/capture-match", root);
	snprintf(planted, sizeof planted, "%s/capture-planted", root);
	make_capture(match, -1);
	make_capture(planted, 1);

	snprintf(out, sizeof out, "%s/d13-match.json", root);
	cJSON* j = check_dir(match, out);
	CHECKF(j != NULL, "matching heap: no JSON");
	if (j) {
		cJSON* d = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(j, "dirs"), 0);
		CHECKF(d != NULL, "matching heap: no dir");
		CHECKF(flag(j, "d13_met"), "matching heap: d13 not met");
		if (d) {
			const cJSON* auth = cJSON_GetObjectItemCaseSensitive(d, "authoritative");
			const cJSON* inf = cJSON_GetObjectItemCaseSensitive(d, "inferred");
			CHECKF(flag(auth, "met"), "matching heap: authoritative not met");
			CHECKF(flag(inf, "met"), "matching heap: inferred not met");
			CHECKF(num(auth, "falsely_dead_ranges") == 0, "matching heap: falsely dead ranges");
			CHECKF(
				num(auth, "n") == 1 && num(auth, "recognized") == 1, "matching heap: population"
			);
			const cJSON* row =
				cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(d, "snapshots"), 0);
			CHECKF(row != NULL, "matching heap: no snapshot row");
			if (row) {
				const cJSON* ra = cJSON_GetObjectItemCaseSensitive(row, "authoritative");
				CHECKF(
					!strcmp(
						cJSON_GetObjectItemCaseSensitive(ra, "mode")->valuestring, "authoritative"
					),
					"matching heap: manifest not used"
				);
				CHECKF(num(ra, "falsely_dead_ranges") == 0, "matching heap: row falsely dead");
			}
			const cJSON* bare =
				cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(d, "without_ledger"), 0);
			CHECKF(bare && !strcmp(bare->valuestring, "0001-bare.mem"), "bare snapshot not listed");
		}
		cJSON_Delete(j);
	}

	snprintf(out, sizeof out, "%s/d13-planted.json", root);
	j = check_dir(planted, out);
	CHECKF(j != NULL, "planted heap: no JSON");
	if (j) {
		cJSON* d = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(j, "dirs"), 0);
		CHECKF(!flag(j, "d13_met"), "planted heap: d13 met");
		if (d) {
			const cJSON* auth = cJSON_GetObjectItemCaseSensitive(d, "authoritative");
			CHECKF(!flag(auth, "met"), "planted heap: authoritative met");
			CHECKF(
				num(auth, "falsely_dead_ranges") == 1, "planted heap: %g falsely dead ranges",
				num(auth, "falsely_dead_ranges")
			);
			const cJSON* row =
				cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(d, "snapshots"), 0);
			const cJSON* ra = row ? cJSON_GetObjectItemCaseSensitive(row, "authoritative") : NULL;
			CHECKF(ra && num(ra, "falsely_dead_ranges") == 1, "planted heap: row ranges");
			CHECKF(
				ra && num(ra, "falsely_dead_bytes") == CHUNK - 16,
				"planted heap: %g falsely dead bytes", ra ? num(ra, "falsely_dead_bytes") : -1
			);
			const cJSON* inf = cJSON_GetObjectItemCaseSensitive(d, "inferred");
			CHECKF(num(inf, "falsely_dead_ranges") == 1, "planted heap: inferred did not see it");
		}
		cJSON_Delete(j);
	}
}

int main(void) {
	make_root(root, sizeof root);
	test_d13();
	return t_done("test_p4d13");
}
