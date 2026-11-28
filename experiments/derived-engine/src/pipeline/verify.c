#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "dsl.h"
#include "util.h"

static double now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double) ts.tv_sec * 1e9 + (double) ts.tv_nsec;
}

static int cmp_dbl(const void* a, const void* b) {
	double x = *(const double*) a, y = *(const double*) b;
	return x < y ? -1 : x > y;
}

static int cmp_u32(const void* a, const void* b) {
	uint32_t x = *(const uint32_t*) a, y = *(const uint32_t*) b;
	return x < y ? -1 : x > y;
}

// full encode, decode and byte comparison on every sample the program beats the catalog on
int dm_verify_program(const dm_dsl* p, const dm_sample* s, size_t ns, dm_verify_res* r) {
	memset(r, 0, sizeof *r);
	if (!dm_dsl_valid(p)) return DM_EINVAL;
	uint32_t* bits = malloc(ns ? ns * sizeof *bits : 1);
	uint32_t* fam = malloc(ns ? ns * sizeof *fam : 1);
	double* med = malloc(DM_VERIFY_TIMED_PAGES * sizeof *med);
	if (!bits || !fam || !med) {
		free(bits);
		free(fam);
		free(med);
		return DM_ENOMEM;
	}
	int rc = dm_screen_cpu(DM_PATH_AUTO, 1, p, 1, s, ns, bits);
	if (rc) goto out;
	size_t nfam = 0;
	for (size_t i = 0; i < ns; i++) {
		int cost = dm_dsl_bytes(bits[i]);
		if (bits[i] == UINT32_MAX || cost >= (int) s[i].best_cost) continue;
		r->pages_won++;
		fam[nfam++] = s[i].family;
		dm_dsl_ctx c;
		dm_dsl_ctx_of(&s[i], &c);
		dm_buf enc = {0};
		uint8_t page[DM_PAGE];
		int ok = dm_dsl_encode_page(p, &c, s[i].cur, 0, &enc) == DM_OK;
		if (ok && enc.n != (size_t) cost) {
			r->size_mismatch++;
			ok = 0;
		}
		if (ok)
			ok = dm_dsl_decode_page(p, &c, enc.p, enc.n, page) == DM_OK &&
				 memcmp(page, s[i].cur, DM_PAGE) == 0;
		if (ok) {
			r->pages_ok++;
			r->bytes_saved += (uint64_t) ((int) s[i].best_cost - (int) enc.n);
			if (r->timed_pages < DM_VERIFY_TIMED_PAGES) {
				double t[5];
				for (int k = 0; k < 5; k++) {
					double t0 = now_ns();
					dm_dsl_decode_page(p, &c, enc.p, enc.n, page);
					t[k] = now_ns() - t0;
				}
				qsort(t, 5, sizeof t[0], cmp_dbl);
				med[r->timed_pages++] = t[2];
			}
		}
		else {
			r->pages_bad++;
		}
		dm_buf_free(&enc);
	}
	if (r->timed_pages) {
		qsort(med, r->timed_pages, sizeof med[0], cmp_dbl);
		r->decode_ns = med[r->timed_pages / 2];
	}
	qsort(fam, nfam, sizeof fam[0], cmp_u32);
	for (size_t i = 0; i < nfam; i++) r->families += i == 0 || fam[i] != fam[i - 1];
out:
	free(bits);
	free(fam);
	free(med);
	return rc;
}

int dm_catalog_write(
	const char* path, const dm_catalog_entry* e, size_t n, uint64_t epoch, dm_error* err
) {
	dm_buf b = {0};
	dm_buf_printf(
		&b, "{\"schema\":%d,\"epoch\":%llu,\"programs\":[", DM_SCHEMA, (unsigned long long) epoch
	);
	int first = 1;
	for (size_t i = 0; i < n; i++) {
		const dm_verify_res* v = &e[i].v;
		if (v->pages_bad || v->size_mismatch || !v->pages_won || v->pages_ok != v->pages_won)
			continue;
		char text[256];
		if (dm_dsl_print(&e[i].d, text, sizeof text)) continue;
		dm_buf_printf(
			&b,
			"%s{\"program\":\"%s\",\"width\":%d,\"bytes_program\":%zu,\"bytes_theta\":%zu,"
			"\"nops\":%d,\"gain_train\":%lld,\"gain_val\":%lld,\"gain_release\":null,"
			"\"wins_val\":%u,\"families_val\":%u,"
			"\"verified\":{\"pages_won\":%llu,\"pages_ok\":%llu,\"bytes_saved\":%llu,"
			"\"decode_ns\":%.0f,\"timed_pages\":%u,\"families\":%u}}",
			first ? "" : ",", text, e[i].d.w, e[i].bytes_program, e[i].bytes_theta,
			dm_dsl_nops(&e[i].d), (long long) e[i].gain_train, (long long) e[i].gain_val,
			e[i].wins_val, e[i].families_val, (unsigned long long) v->pages_won,
			(unsigned long long) v->pages_ok, (unsigned long long) v->bytes_saved, v->decode_ns,
			v->timed_pages, v->families
		);
		first = 0;
	}
	dm_buf_printf(&b, "]}\n");
	int rc = dm_write_file(path, b.p, b.n, err);
	dm_buf_free(&b);
	return rc;
}
