#include <cuda_runtime.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// engine.h uses the C spelling of static_assert
#define _Static_assert static_assert
extern "C" {
#include "../src/discovery/dsl.h"
}

#define TPB 256
#define TILE 8
#define EXT_CUR 8192
#define EXT_N (12288 + 128)
#define PAR_Z 64
#define PAR_N (64 + 4096 + 64)
#define MOD_N 4096
#define MAX_SLOTS 4
#define BITS_CAP (64u << 20) // bytes of one launch's score matrix

// #region device

__device__ static inline uint64_t dmask(int w) {
	return w >= 8 ? ~0ull : (1ull << (8 * w)) - 1;
}

__device__ static inline uint64_t ldle(const uint8_t* p, int w) {
	uint64_t v = 0;
	for (int j = 0; j < w; j++) v |= (uint64_t) p[j] << (8 * j);
	return v;
}

__device__ static inline uint64_t dapply(int op, uint64_t a, uint64_t b, uint64_t c, int w) {
	const uint64_t m = dmask(w);
	const unsigned sh = (unsigned) (8 * w - 1);
	switch (op) {
		case DSL_ADD: return (a + b) & m;
		case DSL_SUB: return (a - b) & m;
		case DSL_XOR: return a ^ b;
		case DSL_AND: return a & b;
		case DSL_OR: return a | b;
		case DSL_SHL: return (a << (b & sh)) & m;
		case DSL_SHR: return a >> (b & sh);
		case DSL_MUL: return (a * b) & m;
		case DSL_MIN: return a < b ? a : b;
		case DSL_MAX: return a > b ? a : b;
		case DSL_AVG: return (a & b) + ((a ^ b) >> 1);
		case DSL_MED3: {
			uint64_t lo = a < b ? a : b, hi = a < b ? b : a;
			uint64_t t = hi < c ? hi : c;
			return lo > t ? lo : t;
		}
		case DSL_SEL: return a ? b : c;
	}
	return 0;
}

__global__ void screen_kernel(
	const dm_dsl* progs, const dm_sample* samples, uint32_t ns, uint32_t* bits
) {
	__shared__ dm_dsl sp;
	__shared__ __align__(16) uint8_t ext[EXT_N];
	__shared__ __align__(16) uint8_t par[PAR_N];
	__shared__ __align__(16) uint8_t mod[MOD_N];
	__shared__ __align__(16) uint32_t zraw[4096];
	__shared__ uint32_t part[TPB];
	__shared__ uint32_t tot[64];
	const uint32_t p = blockIdx.x;
	const uint32_t t = threadIdx.x;
	if (t == 0) sp = progs[p];
	__syncthreads();
	const int w = sp.w, nel = 4096 / w;
	if (sp.n == 0) {
		for (uint32_t i = t; i < TILE; i += TPB) {
			uint32_t s = blockIdx.y * TILE + i;
			if (s < ns) bits[(size_t) p * ns + s] = UINT32_MAX;
		}
		return;
	}
	const uint64_t m = dmask(w);
	const int K = 8 * w, G = TPB / K;
	const int L = w <= 2 ? 15 : w == 4 ? 31 : 63, B = 8 * w;
	uint32_t* z32 = zraw;
	uint64_t* z64 = (uint64_t*) zraw;
	for (uint32_t i = t; i < 1024; i += TPB) ((uint32_t*) ext)[i] = 0;
	for (uint32_t i = t; i < (EXT_N - 12288) / 4; i += TPB) ((uint32_t*) (ext + 12288))[i] = 0;
	for (uint32_t i = t; i < PAR_Z / 4; i += TPB) ((uint32_t*) par)[i] = 0;
	for (uint32_t i = t; i < (PAR_N - PAR_Z - 4096) / 4; i += TPB)
		((uint32_t*) (par + PAR_Z + 4096))[i] = 0;
	for (uint32_t ti = 0; ti < TILE; ti++) {
		const uint32_t s = blockIdx.y * TILE + ti;
		if (s >= ns) break;
		const dm_sample* x = samples + s;
		const int keyframe = x->page % 8 == 0;
		for (uint32_t i = t; i < 1024; i += TPB) {
			((uint32_t*) (ext + 4096))[i] = keyframe ? 0u : ((const uint32_t*) x->left)[i];
			((uint32_t*) (ext + EXT_CUR))[i] = ((const uint32_t*) x->cur)[i];
			((uint32_t*) (par + PAR_Z))[i] = x->has_parent ? ((const uint32_t*) x->parent)[i] : 0u;
			((uint32_t*) mod)[i] = x->has_module ? ((const uint32_t*) x->module)[i] : 0u;
		}
		__syncthreads();
		const int64_t lagc = x->lag_c, lags = x->lag_s;
		for (int e = (int) t; e < nel; e += TPB) {
			uint64_t stk[DM_DSL_MAXTOK];
			int top = 0;
			for (int k = 0; k < sp.n; k++) {
				const int op = sp.t[k].op;
				if (op <= DSL_CONST) {
					uint64_t v = 0;
					if (op == DSL_CONST) {
						v = sp.t[k].arg & m;
					}
					else if (op == DSL_PAR || op == DSL_PARM || op == DSL_PARP) {
						int ee = e + (op == DSL_PARM ? -1 : op == DSL_PARP ? 1 : 0);
						v = ldle(par + PAR_Z + ee * w, w);
					}
					else if (op == DSL_MOD) {
						v = ldle(mod + e * w, w);
					}
					else {
						int64_t lb = op == DSL_LAG    ? (int64_t) sp.t[k].arg * w
									 : op == DSL_LC   ? lagc
									 : op == DSL_LS   ? lags
									 : op == DSL_LSMC ? lags - lagc
													  : lags + lagc;
						if (lb > 0 && lb < 8192) {
							v = ldle(ext + EXT_CUR - lb + (int64_t) e * w, w);
							if (lb < w) v &= (1ull << (8 * lb)) - 1;
						}
					}
					stk[top++] = v;
				}
				else if (op < DSL_MED3) {
					uint64_t b = stk[--top], a = stk[--top];
					stk[top++] = dapply(op, a, b, 0, w);
				}
				else {
					uint64_t c = stk[--top], b = stk[--top], a = stk[--top];
					stk[top++] = dapply(op, a, b, c, w);
				}
			}
			uint64_t cu = ldle(ext + EXT_CUR + e * w, w);
			uint64_t d = (cu - stk[0]) & m;
			uint64_t zz = ((d << 1) ^ (0 - (d >> (8 * w - 1)))) & m;
			if (w == 8)
				z64[e] = zz;
			else
				z32[e] = (uint32_t) zz;
		}
		__syncthreads();
		{
			const int k = (int) t % K, g = (int) t / K;
			uint32_t acc = 0;
			if (g < G) {
				for (int e = g; e < nel; e += G) {
					uint64_t z = w == 8 ? z64[e] : z32[e];
					uint64_t q = z >> k;
					acc += q < (uint64_t) L ? (uint32_t) (q + 1 + k) : (uint32_t) (L + B);
				}
			}
			part[t] = acc;
		}
		__syncthreads();
		if (t < (uint32_t) K) {
			uint32_t sum = 0;
			for (int g = 0; g < G; g++) sum += part[g * K + t];
			tot[t] = sum;
		}
		__syncthreads();
		if (t == 0) {
			uint32_t best = 0xffffffffu;
			for (int k = 0; k < K; k++) best = tot[k] < best ? tot[k] : best;
			bits[(size_t) p * ns + s] = best;
		}
		__syncthreads();
	}
}

// #endregion

// #region host

static struct {
	int ready;
	uint64_t cap, used;
	dm_sample* sample[MAX_SLOTS];
	size_t ns[MAX_SLOTS];
	dm_dsl* dprogs;
	uint32_t* dbits;
	size_t dprogs_cap, dbits_cap;
	dm_dsl* stage;
	size_t stage_cap;
	cudaDeviceProp prop;
} G;

static int cuda_fail(dm_error* err, const char* what, cudaError_t e) {
	if (err) {
		err->code = DM_ESUB;
		snprintf(err->msg, sizeof err->msg, "cuda %s: %s", what, cudaGetErrorString(e));
	}
	return DM_ESUB;
}

extern "C" int dm_gpu_init(uint64_t mem_cap, dm_error* err) {
	if (G.ready) return DM_OK;
	cudaError_t e = cudaSetDevice(0);
	if (e != cudaSuccess) return cuda_fail(err, "set device", e);
	size_t fr = 0, tot = 0;
	if ((e = cudaMemGetInfo(&fr, &tot)) != cudaSuccess) return cuda_fail(err, "mem info", e);
	if (fr < (512ull << 20)) {
		if (err) {
			err->code = DM_ELIMIT;
			snprintf(err->msg, sizeof err->msg, "only %zu MiB of GPU memory free", fr >> 20);
		}
		return DM_ELIMIT;
	}
	cudaGetDeviceProperties(&G.prop, 0);
	G.cap = mem_cap < fr ? mem_cap : fr;
	G.used = 0;
	G.ready = 1;
	return DM_OK;
}

extern "C" int dm_gpu_load(int slot, const dm_sample* samples, size_t ns, dm_error* err) {
	if (!G.ready || slot < 0 || slot >= MAX_SLOTS) return DM_EINVAL;
	size_t bytes = ns * sizeof(dm_sample);
	uint64_t other = G.used - (uint64_t) G.ns[slot] * sizeof(dm_sample);
	if (other + bytes + BITS_CAP > G.cap) {
		if (err) {
			err->code = DM_ELIMIT;
			snprintf(
				err->msg, sizeof err->msg, "samples need %zu MiB, cap leaves %llu MiB", bytes >> 20,
				(unsigned long long) ((G.cap - other) >> 20)
			);
		}
		return DM_ELIMIT;
	}
	if (G.sample[slot]) cudaFree(G.sample[slot]);
	G.sample[slot] = NULL;
	G.used = other;
	G.ns[slot] = 0;
	cudaError_t e = cudaMalloc((void**) &G.sample[slot], bytes ? bytes : 1);
	if (e != cudaSuccess) return cuda_fail(err, "malloc samples", e);
	if ((e = cudaMemcpy(G.sample[slot], samples, bytes, cudaMemcpyHostToDevice)) != cudaSuccess)
		return cuda_fail(err, "copy samples", e);
	G.ns[slot] = ns;
	G.used += bytes;
	return DM_OK;
}

static int grow(void** p, size_t* cap, size_t need, dm_error* err) {
	if (need <= *cap) return DM_OK;
	if (*p) cudaFree(*p);
	*p = NULL;
	*cap = 0;
	cudaError_t e = cudaMalloc(p, need);
	if (e != cudaSuccess) return cuda_fail(err, "malloc scratch", e);
	*cap = need;
	return DM_OK;
}

static double g_kernel_ms;

extern "C" int dm_gpu_screen(
	int slot, const dm_dsl* progs, size_t np, uint32_t* bits, dm_error* err
) {
	if (!G.ready || slot < 0 || slot >= MAX_SLOTS || !G.sample[slot]) return DM_EINVAL;
	size_t ns = G.ns[slot];
	if (!np || !ns) return DM_OK;
	size_t chunk = BITS_CAP / (ns * 4);
	if (chunk < 1) chunk = 1;
	if (chunk > 65535 * 8) chunk = 65535 * 8;
	if (chunk > np) chunk = np;
	if (G.stage_cap < chunk) {
		free(G.stage);
		G.stage = (dm_dsl*) malloc(chunk * sizeof(dm_dsl));
		G.stage_cap = G.stage ? chunk : 0;
		if (!G.stage) return DM_ENOMEM;
	}
	if (grow((void**) &G.dprogs, &G.dprogs_cap, chunk * sizeof(dm_dsl), err)) return DM_ESUB;
	if (grow((void**) &G.dbits, &G.dbits_cap, chunk * ns * 4, err)) return DM_ESUB;
	cudaEvent_t e0, e1;
	cudaEventCreate(&e0);
	cudaEventCreate(&e1);
	int rc = DM_OK;
	for (size_t a = 0; a < np && !rc; a += chunk) {
		size_t n = a + chunk < np ? chunk : np - a;
		for (size_t i = 0; i < n; i++) {
			G.stage[i] = progs[a + i];
			if (!dm_dsl_valid(&G.stage[i])) G.stage[i].n = 0;
		}
		cudaError_t e = cudaMemcpy(G.dprogs, G.stage, n * sizeof(dm_dsl), cudaMemcpyHostToDevice);
		if (e != cudaSuccess) {
			rc = cuda_fail(err, "copy programs", e);
			break;
		}
		dim3 grid((unsigned) n, (unsigned) ((ns + TILE - 1) / TILE));
		cudaEventRecord(e0);
		screen_kernel<<<grid, TPB>>>(G.dprogs, G.sample[slot], (uint32_t) ns, G.dbits);
		cudaEventRecord(e1);
		e = cudaGetLastError();
		if (e == cudaSuccess) e = cudaEventSynchronize(e1);
		if (e != cudaSuccess) {
			rc = cuda_fail(err, "kernel", e);
			break;
		}
		float ms = 0;
		cudaEventElapsedTime(&ms, e0, e1);
		g_kernel_ms += ms;
		e = cudaMemcpy(bits + a * ns, G.dbits, n * ns * 4, cudaMemcpyDeviceToHost);
		if (e != cudaSuccess) rc = cuda_fail(err, "copy scores", e);
	}
	cudaEventDestroy(e0);
	cudaEventDestroy(e1);
	return rc;
}

// kernel time in milliseconds since the last call; the benchmark reads it
extern "C" double dm_gpu_kernel_ms_take(void) {
	double v = g_kernel_ms;
	g_kernel_ms = 0;
	return v;
}

extern "C" int dm_gpu_info_get(dm_gpu_info* gi) {
	if (!G.ready) return DM_ENOTSUP;
	memset(gi, 0, sizeof *gi);
	snprintf(gi->name, sizeof gi->name, "%.63s", G.prop.name);
	size_t fr = 0, tot = 0;
	cudaMemGetInfo(&fr, &tot);
	gi->mem_total = tot;
	gi->mem_free = fr;
	gi->mem_used_by_us = G.used + G.dprogs_cap + G.dbits_cap;
	gi->power_mw = -1;
	return DM_OK;
}

extern "C" void dm_gpu_shutdown(void) {
	if (!G.ready) return;
	for (int i = 0; i < MAX_SLOTS; i++) {
		if (G.sample[i]) cudaFree(G.sample[i]);
	}
	if (G.dprogs) cudaFree(G.dprogs);
	if (G.dbits) cudaFree(G.dbits);
	free(G.stage);
	memset(&G, 0, sizeof G);
}

// #endregion
