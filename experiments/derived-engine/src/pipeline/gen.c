#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "gen.h"

// #region encoding

enum
{
	L_I,
	L_B,
	L_N,
	L_S,
	L_X,
	L_A,
	L_J,
	L_C,
	L_K,
	L_COUNT
};

static int u8(dm_buf* b, uint8_t v) {
	return dm_buf_put(b, &v, 1);
}

static int uleb(dm_buf* b, uint64_t v) {
	do {
		uint8_t byte = v & 0x7f;
		v >>= 7;
		if (v) byte |= 0x80;
		if (u8(b, byte)) return DM_ENOMEM;
	} while (v);
	return DM_OK;
}

static int sleb(dm_buf* b, int64_t v) {
	for (;;) {
		uint8_t byte = v & 0x7f;
		v >>= 7;
		if ((v == 0 && !(byte & 0x40)) || (v == -1 && (byte & 0x40))) return u8(b, byte);
		if (u8(b, byte | 0x80)) return DM_ENOMEM;
	}
}

// every emitter returns 0 on success; a nonzero value stops the chain
static int get(dm_buf* b, int local) {
	return u8(b, 0x20) || uleb(b, (uint64_t) local);
}

static int set(dm_buf* b, int local) {
	return u8(b, 0x21) || uleb(b, (uint64_t) local);
}

static int konst(dm_buf* b, uint32_t v) {
	return u8(b, 0x41) || sleb(b, (int64_t) (int32_t) v);
}

static int ins(dm_buf* b, uint8_t code) {
	return u8(b, code);
}

// load and store take an alignment and an offset; i32.store8 takes alignment 0
static int mem(dm_buf* b, uint8_t code, uint32_t offset) {
	return u8(b, code) || uleb(b, code == 0x3a ? 0 : 2) || uleb(b, offset);
}

static int open_block(dm_buf* b, uint8_t kind) {
	return u8(b, kind) || u8(b, 0x40);
}

// #endregion

// #region loops and lcg

// x = x * 1664525 + 1013904223 (mod 2^32), state in L_S
static int lcg(dm_buf* b) {
	return get(b, L_S) || konst(b, 1664525) || ins(b, 0x6c) || konst(b, 1013904223) ||
		   ins(b, 0x6a) || set(b, L_S);
}

// for (idx = 0; idx < limit; idx++) with limit in local `limit`
static int loop_open(dm_buf* b, int idx, int limit) {
	return konst(b, 0) || set(b, idx) || open_block(b, 0x02) || open_block(b, 0x03) ||
		   get(b, idx) || get(b, limit) || ins(b, 0x4f) || ins(b, 0x0d) || uleb(b, 1);
}

static int loop_close(dm_buf* b, int idx) {
	return get(b, idx) || konst(b, 1) || ins(b, 0x6a) || set(b, idx) || ins(b, 0x0c) ||
		   uleb(b, 0) || ins(b, 0x0b) || ins(b, 0x0b);
}

// #endregion

// #region structures

static int emit_affine(dm_buf* b, uint32_t base, uint32_t n, uint32_t a, uint32_t c) {
	return konst(b, base) || set(b, L_B) || konst(b, n) || set(b, L_N) || loop_open(b, L_I, L_N) ||
		   get(b, L_B) || get(b, L_I) || konst(b, 4) || ins(b, 0x6c) || ins(b, 0x6a) ||
		   get(b, L_I) || konst(b, a) || ins(b, 0x6c) || konst(b, c) || ins(b, 0x6a) ||
		   mem(b, 0x36, 0) || loop_close(b, L_I);
}

static int emit_aos(
	dm_buf* b, uint32_t base, uint32_t stride, uint32_t n, const uint32_t* a, const uint32_t* c
) {
	if (konst(b, base) || set(b, L_B) || konst(b, n) || set(b, L_N) || loop_open(b, L_I, L_N) ||
		get(b, L_B) || get(b, L_I) || konst(b, stride) || ins(b, 0x6c) || ins(b, 0x6a) ||
		set(b, L_A))
		return DM_EINVAL;
	for (uint32_t f = 0; f < 3; f++)
		if (get(b, L_A) || get(b, L_I) || konst(b, a[f]) || ins(b, 0x6c) || konst(b, c[f]) ||
			ins(b, 0x6a) || mem(b, 0x36, 4 * f))
			return DM_EINVAL;
	return loop_close(b, L_I);
}

static int emit_image(
	dm_buf* b, uint32_t base, uint32_t row_bytes, uint32_t stride, uint32_t rows, uint32_t gx,
	uint32_t gy
) {
	if (konst(b, base) || set(b, L_B) || konst(b, rows) || set(b, L_N) || konst(b, row_bytes) ||
		set(b, L_K) || loop_open(b, L_I, L_N) || loop_open(b, L_J, L_K) || get(b, L_B) ||
		get(b, L_I) || konst(b, stride) || ins(b, 0x6c) || ins(b, 0x6a) || get(b, L_J) ||
		ins(b, 0x6a))
		return DM_EINVAL;
	// value: gx * k + gy * row + noise in 0..3, low byte
	if (lcg(b) || get(b, L_J) || konst(b, gx) || ins(b, 0x6c) || get(b, L_I) || konst(b, gy) ||
		ins(b, 0x6c) || ins(b, 0x6a) || get(b, L_S) || konst(b, 29) || ins(b, 0x76) ||
		konst(b, 3) || ins(b, 0x71) || ins(b, 0x6a) || konst(b, 255) || ins(b, 0x71) ||
		mem(b, 0x3a, 0))
		return DM_EINVAL;
	return loop_close(b, L_J) || loop_close(b, L_I);
}

static int emit_list(dm_buf* b, uint32_t base, uint32_t n) {
	if (konst(b, base) || set(b, L_B) || konst(b, n) || set(b, L_N) || loop_open(b, L_I, L_N) ||
		get(b, L_B) || get(b, L_I) || konst(b, 48) || ins(b, 0x6c) || ins(b, 0x6a) || set(b, L_A))
		return DM_EINVAL;
	// header: size, allocated flag (every fourth node is freed), next pointer; payload word 3i+1
	if (get(b, L_A) || konst(b, 48) || mem(b, 0x36, 0)) return DM_EINVAL;
	if (get(b, L_A) || get(b, L_I) || konst(b, 3) || ins(b, 0x71) || konst(b, 3) || ins(b, 0x47) ||
		mem(b, 0x36, 4))
		return DM_EINVAL;
	if (get(b, L_A) || get(b, L_A) || konst(b, 48) || ins(b, 0x6a) || konst(b, 0) || get(b, L_I) ||
		konst(b, 1) || ins(b, 0x6a) || get(b, L_N) || ins(b, 0x49) || ins(b, 0x1b) ||
		mem(b, 0x36, 8))
		return DM_EINVAL;
	if (get(b, L_A) || get(b, L_I) || konst(b, 3) || ins(b, 0x6c) || konst(b, 1) || ins(b, 0x6a) ||
		mem(b, 0x36, 16))
		return DM_EINVAL;
	return loop_close(b, L_I);
}

static int emit_noise(dm_buf* b, uint32_t base, uint32_t n, uint32_t seed) {
	if (konst(b, base) || set(b, L_B) || konst(b, n) || set(b, L_N) || konst(b, seed) ||
		set(b, L_X) || loop_open(b, L_I, L_N))
		return DM_EINVAL;
	static const uint32_t shift[3] = {13, 17, 5};
	static const uint8_t kind[3] = {0x74, 0x76, 0x74}; // shl, shr_u, shl
	for (uint32_t k = 0; k < 3; k++)
		if (get(b, L_X) || get(b, L_X) || konst(b, shift[k]) || ins(b, kind[k]) || ins(b, 0x73) ||
			set(b, L_X))
			return DM_EINVAL;
	if (get(b, L_B) || get(b, L_I) || konst(b, 4) || ins(b, 0x6c) || ins(b, 0x6a) || get(b, L_X) ||
		mem(b, 0x36, 0))
		return DM_EINVAL;
	return loop_close(b, L_I);
}

// copies passive data segment `seg` into memory at base
static int emit_text(dm_buf* b, uint32_t base, uint32_t len, uint32_t seg) {
	return konst(b, base) || konst(b, 0) || konst(b, len) || ins(b, 0xfc) || uleb(b, 8) ||
		   uleb(b, seg) || ins(b, 0x00);
}

// for each 4 KiB page of memory, with probability thr/256, k bytes take new random values
static int emit_mutate(dm_buf* b, uint32_t pages4k, uint32_t thr, uint32_t k) {
	if (konst(b, pages4k) || set(b, L_N) || loop_open(b, L_I, L_N) || lcg(b) || get(b, L_S) ||
		konst(b, 24) || ins(b, 0x76) || konst(b, thr) || ins(b, 0x49) || open_block(b, 0x04) ||
		konst(b, k) || set(b, L_K) || loop_open(b, L_J, L_K) || lcg(b) || get(b, L_I) ||
		konst(b, 12) || ins(b, 0x74) || get(b, L_S) || konst(b, 20) || ins(b, 0x76) ||
		konst(b, 4095) || ins(b, 0x71) || ins(b, 0x6a) || get(b, L_S) || konst(b, 16) ||
		ins(b, 0x76) || mem(b, 0x3a, 0) || loop_close(b, L_J) || ins(b, 0x0b))
		return DM_EINVAL;
	return loop_close(b, L_I);
}

static int emit_spin(dm_buf* b, uint32_t count) {
	return konst(b, count) || set(b, L_C) || open_block(b, 0x03) || get(b, L_C) || konst(b, 1) ||
		   ins(b, 0x6b) || ins(b, 0x22) || uleb(b, L_C) || ins(b, 0x0d) || uleb(b, 0) ||
		   ins(b, 0x0b);
}

// #endregion

// #region plan

static uint64_t sm64(uint64_t* s) {
	uint64_t z = (*s += 0x9e3779b97f4a7c15ull);
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	return z ^ (z >> 31);
}

static const char* words[] = {"river",   "mill",   "stone",   "water",  "morning", "fisher",
							  "net",     "bank",   "weather", "salt",   "road",    "village",
							  "harvest", "market", "bridge",  "garden", "winter",  "lantern",
							  "ledger",  "window", "copper",  "meadow", "signal",  "orchard"};

static int add_region(
	dm_gen_truth* t, uint32_t phase, const char* kind, uint32_t base, uint32_t len, const char* fmt,
	...
) {
	if (t->nregions >= DM_GEN_MAX_REGIONS) return DM_ELIMIT;
	dm_gen_region* r = &t->regions[t->nregions++];
	r->phase = phase;
	snprintf(r->kind, sizeof r->kind, "%s", kind);
	r->base = base;
	r->len = len;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(r->params, sizeof r->params, fmt, ap);
	va_end(ap);
	return DM_OK;
}

// #endregion

int dm_gen_module(uint64_t seed, dm_buf* wasm, dm_gen_truth* t, dm_error* err) {
	memset(t, 0, sizeof *t);
	memset(wasm, 0, sizeof *wasm);
	uint64_t rs = seed;
	t->mem_pages = 16 + (uint32_t) (sm64(&rs) % 1009);
	t->phases = 3 + (uint32_t) (sm64(&rs) % 3);
	uint64_t total = (uint64_t) t->mem_pages * 65536;
	uint64_t per_phase = total / t->phases;
	dm_buf code = {0}, data = {0}, body = {0}, sec = {0};
	uint32_t nseg = 0;
	int rc = DM_OK;

	for (uint32_t p = 0; p < t->phases && rc == DM_OK; p++) {
		uint32_t pbase = (uint32_t) (p * per_phase);
		uint32_t nreg = 2 + (uint32_t) (sm64(&rs) % 3);
		uint32_t slot = (uint32_t) (per_phase / nreg) & ~63u;
		for (uint32_t r = 0; r < nreg && rc == DM_OK; r++) {
			uint32_t base = pbase + r * slot;
			uint64_t x = sm64(&rs);
			uint32_t pick = (uint32_t) (x % 6);
			if (r == 0 && (p == 0 || p == t->phases - 1)) pick = 5; // text anchors both ends
			if (pick == 0) {
				uint32_t n = slot / 4, a = 1 + (uint32_t) ((x >> 8) % 1000),
						 c = (uint32_t) (x >> 20);
				rc = emit_affine(&code, base, n, a, c) ? DM_EINVAL : DM_OK;
				if (!rc) rc = add_region(t, p, "affine", base, n * 4, "a=%u;b=%u;n=%u", a, c, n);
			}
			else if (pick == 1) {
				static const uint32_t strides[4] = {12, 16, 24, 40};
				uint32_t stride = strides[(x >> 4) % 4], n = slot / stride;
				uint32_t a[3] = {1 + (uint32_t) (x % 7), 2 + (uint32_t) ((x >> 8) % 9), 3};
				uint32_t c[3] = {(uint32_t) ((x >> 16) % 500), (uint32_t) ((x >> 24) % 500), 7};
				rc = emit_aos(&code, base, stride, n, a, c) ? DM_EINVAL : DM_OK;
				if (!rc)
					rc = add_region(
						t, p, "aos", base, n * stride,
						"stride=%u;n=%u;fields=3;a=%u,%u,%u;b=%u,%u,%u", stride, n, a[0], a[1],
						a[2], c[0], c[1], c[2]
					);
			}
			else if (pick == 2) {
				static const uint32_t chans[3] = {1, 3, 4};
				uint32_t ch = chans[(x >> 4) % 3];
				uint32_t w = 64 + (uint32_t) ((x >> 8) % 192);
				uint32_t row = w * ch;
				uint32_t stride = row + (((x >> 40) & 1) ? 16 : 0);
				uint32_t h = slot / stride;
				uint32_t gx = 1 + (uint32_t) ((x >> 44) % 3), gy = 1 + (uint32_t) ((x >> 48) % 5);
				rc = emit_image(&code, base, row, stride, h, gx, gy) ? DM_EINVAL : DM_OK;
				if (!rc)
					rc = add_region(
						t, p, "image", base, h * stride,
						"channels=%u;width=%u;row_bytes=%u;stride=%u;rows=%u;gx=%u;gy=%u;noise=0.."
						"3",
						ch, w, row, stride, h, gx, gy
					);
			}
			else if (pick == 3) {
				uint32_t n = slot / 48;
				rc = emit_list(&code, base, n) ? DM_EINVAL : DM_OK;
				if (!rc)
					rc = add_region(
						t, p, "list", base, n * 48,
						"node=48;header=16;nodes=%u;freed=i%%4==3;payload=3i+1", n
					);
			}
			else if (pick == 4) {
				uint32_t n = slot / 4, xs = (uint32_t) x | 1u;
				rc = emit_noise(&code, base, n, xs) ? DM_EINVAL : DM_OK;
				if (!rc)
					rc = add_region(t, p, "noise", base, n * 4, "xorshift32;seed=%u;n=%u", xs, n);
			}
			else {
				uint32_t len = 8192;
				dm_buf text = {0};
				while (text.n < len && rc == DM_OK) {
					const char* wd = words[sm64(&rs) % (sizeof words / sizeof *words)];
					rc = dm_buf_printf(&text, "%s ", wd);
				}
				if (rc == DM_OK) {
					text.n = len; // a cut mid-word is still ASCII
					rc = uleb(&data, 1) || uleb(&data, len) || dm_buf_put(&data, text.p, len);
				}
				if (rc == DM_OK) rc = emit_text(&code, base, len, nseg) ? DM_EINVAL : DM_OK;
				if (rc == DM_OK)
					rc = add_region(
						t, p, "text", base, len, "bytes=%u;source=word-list;segment=%u", len, nseg
					);
				nseg++;
				dm_buf_free(&text);
			}
		}
		if (rc != DM_OK) break;
		static const uint32_t thrs[3] = {32, 64, 128};
		uint32_t thr = thrs[sm64(&rs) % 3];
		uint32_t k = 1u << (2 * (uint32_t) (sm64(&rs) % 4));
		rc = emit_mutate(&code, (uint32_t) (total / 4096), thr, k) ? DM_EINVAL : DM_OK;
		if (rc == DM_OK)
			rc = add_region(
				t, p, "mutate", 0, (uint32_t) total, "k=%u;page_fraction=%u_of_256;pages4k=%u", k,
				thr, (uint32_t) (total / 4096)
			);
		if (rc == DM_OK)
			rc = emit_spin(&code, 100000 + (uint32_t) (sm64(&rs) % 200000)) ? DM_EINVAL : DM_OK;
	}

	if (rc == DM_OK && (code.n == 0 || nseg == 0)) rc = DM_EINVAL;
	if (rc != DM_OK) {
		err->code = rc;
		snprintf(err->msg, sizeof err->msg, "generator failed");
		dm_buf_free(&code);
		dm_buf_free(&data);
		return rc;
	}

	// function body: one group of L_COUNT i32 locals, the code, end
	uleb(&body, 1);
	uleb(&body, L_COUNT);
	u8(&body, 0x7f);
	dm_buf_put(&body, code.p, code.n);
	u8(&body, 0x0b);

	static const uint8_t magic[8] = {0x00, 'a', 's', 'm', 0x01, 0x00, 0x00, 0x00};
	dm_buf_put(wasm, magic, 8);
	// type section: one type, () -> ()
	dm_buf_put(wasm, "\x01\x04\x01\x60\x00\x00", 6);
	// function section: one function of type 0
	dm_buf_put(wasm, "\x03\x02\x01\x00", 4);
	// memory section: one memory, minimum pages, no maximum
	uleb(&sec, 1);
	u8(&sec, 0x00);
	uleb(&sec, t->mem_pages);
	u8(wasm, 0x05);
	uleb(wasm, sec.n);
	dm_buf_put(wasm, sec.p, sec.n);
	// export section: memory 0 and _start 0
	sec.n = 0;
	uleb(&sec, 2);
	uleb(&sec, 6);
	dm_buf_put(&sec, "memory", 6);
	u8(&sec, 0x02);
	uleb(&sec, 0);
	uleb(&sec, 6);
	dm_buf_put(&sec, "_start", 6);
	u8(&sec, 0x00);
	uleb(&sec, 0);
	u8(wasm, 0x07);
	uleb(wasm, sec.n);
	dm_buf_put(wasm, sec.p, sec.n);
	// data count must precede code
	sec.n = 0;
	uleb(&sec, nseg);
	u8(wasm, 0x0c);
	uleb(wasm, sec.n);
	dm_buf_put(wasm, sec.p, sec.n);
	// code section: one body
	sec.n = 0;
	uleb(&sec, 1);
	uleb(&sec, body.n);
	dm_buf_put(&sec, body.p, body.n);
	u8(wasm, 0x0a);
	uleb(wasm, sec.n);
	dm_buf_put(wasm, sec.p, sec.n);
	// data section: passive text segments
	sec.n = 0;
	uleb(&sec, nseg);
	dm_buf_put(&sec, data.p, data.n);
	u8(wasm, 0x0b);
	uleb(wasm, sec.n);
	dm_buf_put(wasm, sec.p, sec.n);

	dm_buf_free(&code);
	dm_buf_free(&data);
	dm_buf_free(&body);
	dm_buf_free(&sec);
	return DM_OK;
}

int dm_gen_truth_tsv(uint64_t seed, const dm_gen_truth* t, dm_buf* out) {
	int rc = dm_buf_printf(out, "seed\tphase\tkind\tbase\tlen\tparams\n");
	for (size_t i = 0; rc == DM_OK && i < t->nregions; i++) {
		const dm_gen_region* r = &t->regions[i];
		rc = dm_buf_printf(
			out, "%llu\t%u\t%s\t%u\t%u\t%s\n", (unsigned long long) seed, r->phase, r->kind,
			r->base, r->len, r->params
		);
	}
	return rc;
}
