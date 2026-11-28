// needs the CUDA object (make CUDA=1); without a usable GPU it reports a skip and exits 0
// usage: test_screen [slow | bench]
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lab.h"

double dm_gpu_kernel_ms_take(void);

static int t_n, t_f;

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		t_n++;                                                                                     \
		if (!(c)) {                                                                                \
			t_f++;                                                                                 \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
		}                                                                                          \
	} while (0)

static double now_s(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double) ts.tv_sec + (double) ts.tv_nsec * 1e-9;
}

static dm_sample* make_samples(size_t ns) {
	dm_sample* s = calloc(ns, sizeof *s);
	for (size_t i = 0; i < ns; i++) {
		int arch = (int) (i % LAB_NARCH);
		dm_lab_gen(arch, 4, (uint32_t) (i / LAB_NARCH), &s[i], NULL);
		if (i % 5 == 0) s[i].page = 8 * (uint32_t) (i / 5 + 1); // keyframes
		if (i % 4 == 1 && !s[i].has_module) {
			s[i].has_module = 1;
			memcpy(s[i].module, s[i].cur, DM_PAGE);
			for (int j = 0; j < DM_PAGE; j += 7) s[i].module[j] ^= (uint8_t) (j * 31);
		}
	}
	return s;
}

static dm_dsl* make_progs(size_t np, int widths, uint64_t seed) {
	dm_dsl* p = calloc(np, sizeof *p);
	dm_rng r;
	dm_rng_seed(&r, seed);
	for (size_t i = 0; i < np; i++) {
		int w = 1 << (dm_rng_below(&r, 4));
		while (!(widths & w)) w = 1 << dm_rng_below(&r, 4);
		dm_dsl_random(&r, w, DM_DSL_MAXTOK, i % 3 ? 64 : 8, &p[i]);
	}
	return p;
}

static void parity(size_t np, size_t ns) {
	dm_sample* s = make_samples(ns);
	dm_dsl* p = make_progs(np, 15, 99);
	dm_error e;
	// invalid programs score UINT32_MAX on both sides; module programs score like any other
	memset(&p[0], 0, sizeof p[0]);
	dm_dsl_parse("w1 m", &p[1], &e);
	uint32_t *cpu = malloc(np * ns * 4), *gpu = malloc(np * ns * 4);
	CHECK(dm_screen_cpu(DM_PATH_AUTO, 4, p, np, s, ns, cpu) == DM_OK);
	CHECK(dm_gpu_load(0, s, ns, &e) == DM_OK);
	double t0 = now_s();
	CHECK(dm_gpu_screen(0, p, np, gpu, &e) == DM_OK);
	double dt = now_s() - t0;
	size_t diff = 0;
	for (size_t i = 0; i < np * ns; i++) diff += cpu[i] != gpu[i];
	CHECK(diff == 0);
	CHECK(gpu[0] == UINT32_MAX && gpu[ns] != UINT32_MAX);
	size_t nmod = 0;
	for (size_t i = 0; i < np; i++) nmod += dm_dsl_uses_mod(&p[i]);
	CHECK(nmod > 10);
	printf(
		"  gpu vs cpu: %zu programs x %zu samples, %zu cells differ, gpu %.2f s\n", np, ns, diff, dt
	);
	free(s);
	free(p);
	free(cpu);
	free(gpu);
}

static void bench(void) {
	enum
	{
		NS = 256,
		NP = 4096
	};
	dm_sample* s = make_samples(NS);
	dm_error e;
	CHECK(dm_gpu_load(0, s, NS, &e) == DM_OK);
	static const int W[4] = {1, 2, 4, 8};
	printf(
		"%-6s %12s %12s %12s %12s %9s\n", "width", "gpu wall/s", "gpu kernel/s", "avx512x4/s",
		"avx2x4/s", "speedup"
	);
	double tg = 0, tc = 0, tk = 0, t2 = 0;
	for (int wi = 0; wi < 4; wi++) {
		dm_dsl* p = make_progs(NP, W[wi], 1234 + (uint64_t) wi);
		uint32_t *a = malloc((size_t) NP * NS * 4), *b = malloc((size_t) NP * NS * 4);
		dm_gpu_screen(0, p, NP, a, &e); // warm up
		dm_gpu_kernel_ms_take();
		double t0 = now_s();
		CHECK(dm_gpu_screen(0, p, NP, a, &e) == DM_OK);
		double g = now_s() - t0, k = dm_gpu_kernel_ms_take() / 1000.0;
		t0 = now_s();
		CHECK(dm_screen_cpu(DM_PATH_AVX512, 4, p, NP, s, NS, b) == DM_OK);
		double c = now_s() - t0;
		double c2 = 0;
		if (dm_screen_path_ok(DM_PATH_AVX2)) {
			t0 = now_s();
			dm_screen_cpu(DM_PATH_AVX2, 4, p, NP, s, NS, b);
			c2 = now_s() - t0;
		}
		CHECK(memcmp(a, b, (size_t) NP * NS * 4) == 0);
		double cells = (double) NP * NS;
		printf(
			"%-6d %12.0f %12.0f %12.0f %12.0f %8.1fx\n", W[wi], cells / g, cells / k, cells / c,
			c2 > 0 ? cells / c2 : 0.0, c / g
		);
		tg += g;
		tk += k;
		tc += c;
		t2 += c2;
		free(p);
		free(a);
		free(b);
	}
	double cells = 4.0 * NP * NS;
	printf(
		"%-6s %12.0f %12.0f %12.0f %12.0f %8.1fx   (program-sample evaluations per second)\n",
		"all", cells / tg, cells / tk, cells / tc, t2 > 0 ? cells / t2 : 0.0, tc / tg
	);
	free(s);
}

int main(int argc, char** argv) {
	dm_error e;
	const char* cap = getenv("DM_GPU_MEM_CAP");
	uint64_t mem_cap = cap ? strtoull(cap, NULL, 10) : 8ull << 30;
	if (dm_gpu_init(mem_cap, &e) != DM_OK) {
		printf("test_screen: skipped, %s\n", e.msg);
		return 0;
	}
	dm_gpu_info gi;
	CHECK(dm_gpu_info_get(&gi) == DM_OK);
	printf(
		"  gpu %s, %llu MiB free of %llu, cap %llu MiB\n", gi.name,
		(unsigned long long) (gi.mem_free >> 20), (unsigned long long) (gi.mem_total >> 20),
		(unsigned long long) (mem_cap >> 20)
	);
	if (argc > 1 && strcmp(argv[1], "bench") == 0) {
		bench();
	}
	else if (argc > 1 && strcmp(argv[1], "slow") == 0) {
		parity(10000, 64);
	}
	else {
		parity(400, 32);
		// a sample set over the cap is refused
		dm_sample* big = calloc(1, sizeof *big);
		CHECK(dm_gpu_load(1, big, (size_t) (mem_cap / sizeof *big) + 10, &e) == DM_ELIMIT);
		free(big);
	}
	dm_gpu_info gi2;
	dm_gpu_info_get(&gi2);
	printf(
		"  gpu memory held by this process: %llu MiB (cap %llu MiB)\n",
		(unsigned long long) (gi2.mem_used_by_us >> 20), (unsigned long long) (mem_cap >> 20)
	);
	CHECK(gi2.mem_used_by_us <= mem_cap);
	dm_gpu_shutdown();
	printf("test_screen: %d checks, %d failed\n", t_n, t_f);
	return t_f ? 1 : 0;
}
