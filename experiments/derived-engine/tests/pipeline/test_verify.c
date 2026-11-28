#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lab.h"

static int t_n, t_f;

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		t_n++;                                                                                     \
		if (!(c)) {                                                                                \
			t_f++;                                                                                 \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
		}                                                                                          \
	} while (0)

static void test_verify(void) {
	static const int ARCH[] = {LAB_P_PARADD, LAB_P_PARGRAD, LAB_P_AVG2D,
							   LAB_P_PLANAR, LAB_P_XOR,     LAB_P_MODPAR};
	enum
	{
		N = 60
	};
	dm_sample* s = calloc(N, sizeof *s);
	dm_error e;
	for (size_t a = 0; a < sizeof ARCH / sizeof ARCH[0]; a++) {
		char text[160];
		dm_dsl p;
		dm_lab_planted_text(ARCH[a], 3, text, sizeof text);
		CHECK(dm_dsl_parse(text, &p, &e) == DM_OK);
		for (uint32_t i = 0; i < N; i++) dm_lab_gen(ARCH[a], 3, i, &s[i], NULL);
		dm_verify_res r;
		CHECK(dm_verify_program(&p, s, N, &r) == DM_OK);
		printf(
			"  %-14s won %llu ok %llu bad %llu saved %llu B decode %.0f ns (%u timed) families "
			"%u\n",
			dm_lab_name(ARCH[a]), (unsigned long long) r.pages_won, (unsigned long long) r.pages_ok,
			(unsigned long long) r.pages_bad, (unsigned long long) r.bytes_saved, r.decode_ns,
			r.timed_pages, r.families
		);
		CHECK(r.pages_won >= N * 8 / 10);
		CHECK(r.pages_ok == r.pages_won && r.pages_bad == 0 && r.size_mismatch == 0);
		CHECK(
			r.bytes_saved > 0 && r.decode_ns > 0 &&
			r.timed_pages == (r.pages_won < 256 ? r.pages_won : 256)
		);
		CHECK(r.families >= 1 && r.families <= 8);
	}
	// a program that cannot beat the catalog wins nothing
	dm_dsl never;
	dm_dsl_parse("w1 k7", &never, &e);
	dm_verify_res r;
	CHECK(dm_verify_program(&never, s, N, &r) == DM_OK && r.pages_won == 0 && r.decode_ns == 0);
	// refused programs
	dm_dsl bad;
	memset(&bad, 0, sizeof bad);
	CHECK(dm_verify_program(&bad, s, N, &r) == DM_EINVAL);
	dm_dsl_parse("w1 m", &bad, &e);
	CHECK(
		dm_verify_program(&bad, s, N, &r) == DM_OK && r.pages_ok == r.pages_won && r.pages_bad == 0
	);
	CHECK(dm_verify_program(&never, s, 0, &r) == DM_OK && r.pages_won == 0);
	free(s);
}

static void test_catalog(void) {
	char dir[] = "/tmp/dm-verify-XXXXXX";
	if (!mkdtemp(dir)) {
		CHECK(0);
		return;
	}
	char path[300];
	snprintf(path, sizeof path, "%s/catalog.json", dir);
	dm_catalog_entry ent[3];
	memset(ent, 0, sizeof ent);
	dm_error e;
	dm_dsl_parse("w4 p k11620096 +", &ent[0].d, &e);
	dm_dsl_parse("w1 x1 x2 +", &ent[1].d, &e);
	dm_dsl_parse("w4 x2 x5 ^", &ent[2].d, &e);
	for (int i = 0; i < 3; i++) {
		ent[i].v.pages_won = ent[i].v.pages_ok = 10;
		ent[i].v.bytes_saved = 1000;
		ent[i].v.decode_ns = 1234;
		ent[i].gain_val = 900;
	}
	ent[1].v.pages_bad = 1;
	CHECK(dm_catalog_write(path, ent, 3, 4, &e) == DM_OK);
	FILE* f = fopen(path, "r");
	char buf[4096] = {0};
	CHECK(f && fread(buf, 1, sizeof buf - 1, f) > 0);
	if (f) fclose(f);
	CHECK(
		strstr(buf, "\"epoch\":4") && strstr(buf, "w4 p k11620096 +") && strstr(buf, "w4 x2 x5 ^")
	);
	CHECK(!strstr(buf, "w1 x1 x2 +"));
	CHECK(dm_catalog_write(path, ent, 0, 5, &e) == DM_OK);
	f = fopen(path, "r");
	memset(buf, 0, sizeof buf);
	CHECK(f && fread(buf, 1, sizeof buf - 1, f) > 0);
	if (f) fclose(f);
	CHECK(strstr(buf, "\"programs\":[]"));
	CHECK(dm_catalog_write("/nonexistent-dir/x.json", ent, 1, 1, &e) != DM_OK);
}

int main(void) {
	test_verify();
	test_catalog();
	printf("test_verify: %d checks, %d failed\n", t_n, t_f);
	return t_f ? 1 : 0;
}
