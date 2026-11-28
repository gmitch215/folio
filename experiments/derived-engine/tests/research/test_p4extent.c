#include "../../src/research/p4extent.h"
#include "../../vendor/cjson/cJSON.h"
#include "core_test.h"

static char root[600];

// a 1 MiB image: the heap starts at 16 KiB, the top chunk at 192 KiB, the segment ends at brk
#define MEMN 1048576u
#define BASE 16384u
#define BRK 524288u
#define TOP 196608u
#define TOPSIZE (BRK - 40u - TOP)
#define MSTATE 2048u
#define PEAKN (BRK + 65536u)

static uint8_t img[MEMN], ledger[16 + 5 * 20];

static void put32(uint8_t* b, size_t off, uint32_t v) {
	for (int j = 0; j < 4; j++) b[off + j] = (uint8_t) (v >> (8 * j));
}

static void write_bytes(const char* path, const void* p, size_t n) {
	dm_error e = {0};
	CHECK(dm_write_file(path, p, n, &e) == DM_OK);
}

// the allocator words of a dlmalloc heap whose top chunk and fencepost agree with brk
static void build_image(int fence_ok) {
	memset(img, 0, MEMN);
	put32(img, MSTATE + 12, TOPSIZE);
	put32(img, MSTATE + 24, TOP);
	put32(img, MSTATE + 432, BRK - BASE);
	put32(img, MSTATE + 436, BRK - BASE + 65536);
	put32(img, MSTATE + 448, BASE);
	put32(img, MSTATE + 452, BRK - BASE);
	put32(img, TOP + 4, TOPSIZE | 1);
	put32(img, BRK - 36, fence_ok ? 40 : 0);
}

// alloc A, alloc B, alloc C, free B, alloc D; the first boundary is after 3 events, the second
// after 5
static void build_ledger(void) {
	static const uint32_t ev[5][3] = {
		{1, 0x4008, 100},  {1, 0x5008, 4000}, {1, 0x20008, 1000},
		{2, 0x5008, 4000}, {1, 0x6008, 200},
	};
	put32(ledger, 0, 0x4c574643u);
	put32(ledger, 4, 1);
	put32(ledger, 8, 20);
	put32(ledger, 12, 5);
	for (int i = 0; i < 5; i++) {
		uint8_t* r = ledger + 16 + (size_t) i * 20;
		put32(r, 0, ev[i][0]);
		put32(r, 4, ev[i][1]);
		put32(r, 8, ev[i][2]);
		put32(r, 12, ev[i][2]);
		put32(r, 16, 0);
	}
}

// copy_index < 0 writes "peak": null
static void write_manifest(
	const char* path, unsigned events, unsigned long long live, const char* chain, int bad,
	int copy_index
) {
	char m[1000], peak[64];
	if (copy_index < 0)
		snprintf(peak, sizeof peak, "null");
	else
		snprintf(peak, sizeof peak, "{\"copy_index\": %d}", copy_index);
	snprintf(
		m, sizeof m,
		"{\"format\": 1, \"memory_bytes\": %u, \"heap_base\": %u, \"brk\": %u, \"stack_lo\": 8192,"
		" \"stack_hi\": %u, \"mstate\": %u, \"events\": %u, \"live_bytes\": %llu, \"chain\": "
		"\"%s\","
		" \"peak\": %s, \"checks_failed\": [%s],"
		" \"layout\": {\"heap_base\": %u, \"data_end\": 4096, \"off_top\": 24, \"off_topsize\": 12,"
		" \"off_seg\": 448, \"sizeof_mstate\": 472, \"chunk_overhead\": 4}}\n",
		MEMN, BASE, BRK, BASE, MSTATE, events, live, chain, peak, bad ? "\"ledger replays\"" : "",
		BASE
	);
	write_bytes(path, m, strlen(m));
}

// one stem: its image, its ledger and its manifest
static void write_stem(
	const char* dir, const char* stem, unsigned events, unsigned long long live, const char* chain,
	int fence_ok
) {
	char p[800];
	build_image(fence_ok);
	snprintf(p, sizeof p, "%s/%s.mem", dir, stem);
	write_bytes(p, img, MEMN);
	snprintf(p, sizeof p, "%s/%s.ledger.bin", dir, stem);
	write_bytes(p, ledger, 16 + (size_t) 5 * 20);
	snprintf(p, sizeof p, "%s/%s.manifest.json", dir, stem);
	write_manifest(p, events, live, chain, 0, -1);
}

static cJSON* load(const char* path) {
	dm_error e = {0};
	dm_buf b = {0};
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

static const cJSON* find(const cJSON* arr, const char* dir, const char* stem) {
	for (int i = 0; i < cJSON_GetArraySize(arr); i++) {
		const cJSON* r = cJSON_GetArrayItem(arr, i);
		const cJSON* d = cJSON_GetObjectItemCaseSensitive(r, "dir");
		const cJSON* s = cJSON_GetObjectItemCaseSensitive(r, "stem");
		if (d && s && !strcmp(d->valuestring, dir) && !strcmp(s->valuestring, stem)) return r;
	}
	return NULL;
}

static int skipped(const cJSON* arr, const char* text) {
	for (int i = 0; i < cJSON_GetArraySize(arr); i++)
		if (!strcmp(cJSON_GetArrayItem(arr, i)->valuestring, text)) return 1;
	return 0;
}

static void test_extent(void) {
	char ext[700], warm[700], bad[700], peakd[700], wp[700], out[700], sum[700], rec[700], bat[700];
	snprintf(ext, sizeof ext, "%s/extent", root);
	snprintf(warm, sizeof warm, "%s/drupal-warm", ext);
	snprintf(bad, sizeof bad, "%s/varbase-bad", ext);
	snprintf(peakd, sizeof peakd, "%s/drupal-peak", ext);
	snprintf(wp, sizeof wp, "%s/wordpress-x", ext);
	snprintf(out, sizeof out, "%s/out.json", ext);
	snprintf(sum, sizeof sum, "%s/summary.txt", ext);
	snprintf(rec, sizeof rec, "%s/recipes.json", ext);
	snprintf(bat, sizeof bat, "%s/batch.list", ext);
	mkdir(ext, 0755);
	mkdir(warm, 0755);
	mkdir(bad, 0755);
	mkdir(peakd, 0755);
	build_ledger();
	write_stem(warm, "0000-r1-a", 3, 5100, "drupal-warm-r1", 1);
	write_stem(warm, "0001-r1-b", 5, 1300, "drupal-warm-r1", 1);
	write_stem(warm, "0003-r1-d", 3, 5100, "drupal-warm-r1", 1);
	char p[800];
	snprintf(p, sizeof p, "%s/0002-r1-c.manifest.json", warm);
	write_manifest(p, 3, 5100, "drupal-warm-r1", 1, -1);
	write_stem(bad, "0000-r1-x", 3, 5100, "varbase-bad-r1", 0);

	// a boundary with a smaller spare copy of its memory: the copy's size is the memory it sees
	build_image(1);
	snprintf(p, sizeof p, "%s/0000-r1-p.mem", peakd);
	write_bytes(p, img, MEMN);
	snprintf(p, sizeof p, "%s/0000-r1-p.peak.mem", peakd);
	write_bytes(p, img, PEAKN);
	snprintf(p, sizeof p, "%s/0000-r1-p.ledger.bin", peakd);
	write_bytes(p, ledger, 16 + (size_t) 5 * 20);
	snprintf(p, sizeof p, "%s/0000-r1-p.manifest.json", peakd);
	write_manifest(p, 3, 5100, "drupal-peak-r1", 0, 2);

	// one live block whose chunk ends exactly at the top chunk: 0x20008 + 65532 - 4 == TOP
	char edged[700];
	snprintf(edged, sizeof edged, "%s/drupal-edge", ext);
	mkdir(edged, 0755);
	static uint8_t edge[16 + 20];
	put32(edge, 0, 0x4c574643u);
	put32(edge, 4, 1);
	put32(edge, 8, 20);
	put32(edge, 12, 1);
	put32(edge, 16 + 4, 0x20008);
	put32(edge, 16 + 8, 65532);
	put32(edge, 16 + 12, 65532);
	build_image(1);
	snprintf(p, sizeof p, "%s/0000-r1-e.mem", edged);
	write_bytes(p, img, MEMN);
	snprintf(p, sizeof p, "%s/0000-r1-e.ledger.bin", edged);
	write_bytes(p, edge, sizeof edge);
	snprintf(p, sizeof p, "%s/0000-r1-e.manifest.json", edged);
	write_manifest(p, 1, 65532, "drupal-edge-r1", 0, -1);

	const char* dirs[] = {warm, bad, peakd, edged, wp};
	const char* excl[] = {"drupal-warm/0003-r1-d"};
	dm_p4_extent_opts o = {dirs, 5, excl, 1, out, sum, rec, bat};
	dm_error e = {0};
	CHECK(dm_p4_extent(&o, &e) == DM_OK);

	cJSON* j = load(out);
	CHECK(j != NULL);
	if (!j) return;
	const cJSON* snaps = cJSON_GetObjectItemCaseSensitive(j, "snapshots");
	const cJSON* peaks = cJSON_GetObjectItemCaseSensitive(j, "peaks");
	const cJSON* skip = cJSON_GetObjectItemCaseSensitive(j, "skipped");
	CHECK(cJSON_GetArraySize(snaps) == 5);
	const cJSON* erow = find(snaps, "drupal-edge", "0000-r1-e");
	CHECK(erow != NULL);
	if (erow) {
		CHECK(num(erow, "floor_bytes") == TOP);
		CHECK(num(erow, "checks") == 0x7f);
		CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(erow, "consistent")));
	}
	CHECK(cJSON_GetArraySize(peaks) == 1);
	CHECK(cJSON_GetArraySize(skip) == 3);
	CHECK(skipped(skip, "drupal-warm/0002-r1-c: manifest checks failed"));
	CHECK(skipped(skip, "drupal-warm/0003-r1-d: excluded by --exclude"));
	CHECK(skipped(skip, "wordpress-x: out of scope"));

	const cJSON* a = find(snaps, "drupal-warm", "0000-r1-a");
	CHECK(a != NULL);
	if (a) {
		CHECK(num(a, "live_bytes") == 5100);
		CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(a, "live_bytes_agree")));
		CHECK(num(a, "floor_bytes") == 132076);
		CHECK(num(a, "target_bytes") == 262144);
		CHECK(num(a, "reduction_bytes") == 786432);
		CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(a, "consistent")));
		CHECK(num(a, "checks") == 0x7f);
		const cJSON* pe = cJSON_GetObjectItemCaseSensitive(a, "persistent");
		CHECK(pe && num(pe, "n") == 2);
		CHECK(pe && num(pe, "bytes") == 1100);
		CHECK(pe && num(pe, "end") == 132076);
	}
	const cJSON* b = find(snaps, "drupal-warm", "0001-r1-b");
	CHECK(b != NULL && num(b, "live_bytes") == 1300);
	CHECK(b != NULL && cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(b, "persistent")));

	const cJSON* v = find(snaps, "varbase-bad", "0000-r1-x");
	CHECK(v != NULL);
	if (v) {
		CHECK(num(v, "checks") == 0x5f);
		CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(v, "consistent")));
	}

	const cJSON* pk = find(peaks, "drupal-peak", "0000-r1-p");
	CHECK(pk != NULL);
	if (pk) {
		CHECK(num(pk, "memory_bytes") == PEAKN);
		CHECK(num(pk, "brk") == BRK);
		CHECK(num(pk, "reduction_bytes") == PEAKN - 262144);
		CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(pk, "consistent")));
	}
	cJSON_Delete(j);

	cJSON* r = load(rec);
	CHECK(r != NULL);
	if (r) {
		const cJSON* recipes = cJSON_GetObjectItemCaseSensitive(r, "recipes");
		CHECK(cJSON_GetArraySize(recipes) == 5);
		const cJSON* first = cJSON_GetArrayItem(recipes, 0);
		const cJSON* patch = cJSON_GetObjectItemCaseSensitive(first, "patch");
		CHECK(cJSON_GetArraySize(patch) == 4);
		CHECK(num(cJSON_GetArrayItem(patch, 0), "new") == 65496);
		CHECK(num(cJSON_GetArrayItem(patch, 1), "new") == 245760);
		CHECK(num(cJSON_GetArrayItem(patch, 3), "new") == (65496 | 1));
		CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(first, "d18_valid")));
		for (int i = 0; i < cJSON_GetArraySize(recipes); i++) {
			const cJSON* x = cJSON_GetArrayItem(recipes, i);
			const cJSON* dv = cJSON_GetObjectItemCaseSensitive(x, "d18_valid");
			const cJSON* site = cJSON_GetObjectItemCaseSensitive(x, "site");
			int want = strcmp(site->valuestring, "varbase") != 0;
			CHECK(cJSON_IsTrue(dv) == want);
		}
		cJSON_Delete(r);
	}

	dm_error e2 = {0};
	dm_buf bb = {0}, sb = {0};
	CHECK(dm_read_file(bat, &bb, 4096, &e2) == DM_OK);
	dm_buf_put(&bb, "", 1);
	CHECK(strstr((const char*) bb.p, "drupal-warm/0000-r1-a.mem") != NULL);
	CHECK(dm_read_file(sum, &sb, 1u << 16, &e2) == DM_OK);
	dm_buf_put(&sb, "", 1);
	CHECK(
		strstr((const char*) sb.p, "p4 extent: 5 boundary snapshots, 1 peak copies, 3 skipped") !=
		NULL
	);
	dm_buf_free(&bb);
	dm_buf_free(&sb);
}

int main(void) {
	make_root(root, sizeof root);
	test_extent();
	return t_done("test_p4extent");
}
