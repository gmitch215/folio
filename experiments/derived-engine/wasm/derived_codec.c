// wasm32 page codec for derived memory. codec.c is included unmodified from the engine; the member
// dispatch, the arenas and the exports below are the only new code.
// DERIVED_MASK has one bit per enum dm_pred; zero, raw and the zstd member follow the mask.
// DERIVED_DECODE_ONLY drops the encoder, so a reader links no compressor.
#include <stddef.h>
#include <stdint.h>

#ifndef DERIVED_MASK
	#error DERIVED_MASK is required
#endif
#ifndef DERIVED_PERSIST
	#define DERIVED_PERSIST (256u << 10)
#endif
#define SCRATCH_SIZE (16u << 10)
#define ENC_MAX 4608u
#define DM_ARENA (64u << 10)

static unsigned char parena[DERIVED_PERSIST] __attribute__((aligned(16)));
static unsigned char sarena[SCRATCH_SIZE] __attribute__((aligned(16)));
static size_t poff, soff, speak;

// codec.c mallocs a few exception arrays per encode; they come from the scratch pool, which every
// call resets, so nothing accumulates. zstd contexts live in the persistent pool.
void* malloc(size_t n) {
	soff = (soff + 15) & ~(size_t) 15;
	if (soff + n > SCRATCH_SIZE) return 0;
	void* p = sarena + soff;
	soff += n;
	if (soff > speak) speak = soff;
	return p;
}
void* calloc(size_t n, size_t s) {
	void* p = malloc(n * s);
	if (p) __builtin_memset(p, 0, n * s);
	return p;
}
void free(void* p) {
	(void) p;
}
void* memcpy(void* d, const void* s, size_t n) {
	return __builtin_memcpy(d, s, n);
}
void* memmove(void* d, const void* s, size_t n) {
	return __builtin_memmove(d, s, n);
}
void* memset(void* d, int c, size_t n) {
	return __builtin_memset(d, c, n);
}
int memcmp(const void* a, const void* b, size_t n) {
	const unsigned char *x = a, *y = b;
	for (size_t i = 0; i < n; i++)
		if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
	return 0;
}
size_t strlen(const char* s) {
	size_t n = 0;
	while (s[n]) n++;
	return n;
}

#define ZSTD_STATIC_LINKING_ONLY
#include "codec.c"
#include "codec2.h"

int dm_buf_put(dm_buf* b, const void* p, size_t n) {
	if (b->n + n > b->cap) return DM_ENOMEM;
	memcpy(b->p + b->n, p, n);
	b->n += n;
	return DM_OK;
}

const uint8_t* dm_mem_page(const dm_mem* m, uint32_t page) {
	return page < m->npages ? m->pages[page] : 0;
}

static void* zalloc(void* o, size_t n) {
	(void) o;
	poff = (poff + 15) & ~(size_t) 15;
	if (poff + n > DERIVED_PERSIST) return 0;
	void* p = parena + poff;
	poff += n;
	return p;
}
static void zfree(void* o, void* p) {
	(void) o;
	(void) p;
}

#define HAS(p) ((DERIVED_MASK >> (p)) & 1u)
#define FLAG_PARENT 1u
#define FLAG_MODULE 2u
#define FLAG_FAST 4u // encoder: v1 members, and XR against the parent or module only
#define FLAG_V1 8u   // encoder: the v1 catalog alone
#ifndef DERIVED_MAX_LEVEL
	#define DERIVED_MAX_LEVEL 12
#endif

// the slab JavaScript fills and reads: page, parent page, module page, frame, decoded page
static struct {
	uint8_t page[DM_PAGE];
	uint8_t parent[DM_PAGE];
	uint8_t module[DM_PAGE];
	uint8_t enc[ENC_MAX];
	uint8_t out[DM_PAGE];
} io;

static int warmed;

// a whole 64 KiB Wasm page for the block-level zstd member: the frame in, the page out, or the
// reverse
static struct {
	uint8_t in[DM_PAGE * 16];
	uint8_t out[DM_PAGE * 16 + 1024];
} blk;

// the zstd contexts are made once. The compressors are static contexts, which never reallocate; a
// heap context that sits oversized would reallocate from the bump pool and leak it.
static ZSTD_CCtx* zcb;

static int warm(void) {
	ZSTD_customMem mem = {zalloc, zfree, 0};
	if (HAS(DM_P_ZSTD1)) {
#ifndef DERIVED_DECODE_ONLY
		size_t page_need = ZSTD_estimateCCtxSize_usingCParams(ZSTD_getCParams(1, DM_PAGE, 0));
		size_t block_need = 0;
		for (int l = 1; l <= DERIVED_MAX_LEVEL; l++) {
			size_t n = ZSTD_estimateCCtxSize_usingCParams(ZSTD_getCParams(l, DM_PAGE * 16, 0));
			if (n > block_need) block_need = n;
		}
		void* pw = zalloc(0, page_need + 4096);
		void* bw = zalloc(0, block_need + 4096);
		if (!pw || !bw) return DM_ENOMEM;
		zcc = ZSTD_initStaticCCtx(pw, page_need + 4096);
		zcb = ZSTD_initStaticCCtx(bw, block_need + 4096);
		if (!zcc || !zcb || !(zdc = ZSTD_createDCtx_advanced(mem))) return DM_ENOMEM;
		uint8_t src[DM_PAGE], dst[DM_PAGE + 64];
		for (int i = 0; i < DM_PAGE; i++) src[i] = (uint8_t) ((i * 7) ^ (i >> 5));
		size_t z = ZSTD_compressCCtx(zcc, dst, sizeof dst, src, DM_PAGE, 1);
		if (ZSTD_isError(z)) return DM_EINVAL;
		if (ZSTD_decompressDCtx(zdc, src, DM_PAGE, dst, z) != DM_PAGE) return DM_EINVAL;
		for (int l = 1; l <= DERIVED_MAX_LEVEL; l++) {
			for (int i = 0; i < DM_PAGE * 16; i++)
				blk.in[i] = (uint8_t) ((i * 31) ^ (i >> 7) ^ (i >> 13));
			z = ZSTD_compressCCtx(zcb, blk.out, sizeof blk.out, blk.in, sizeof blk.in, l);
			if (ZSTD_isError(z)) return DM_EINVAL;
		}
#else
		if (!(zdc = ZSTD_createDCtx_advanced(mem))) return DM_ENOMEM;
#endif
	}
	warmed = 1;
	return DM_OK;
}

// the codes that do not fit the accumulator (an escape is L + B bits, 127 for w64) read in words
// instead of bit by bit; the bits consumed and the errors match rice_get_slow
static int br_get(bitr* r, int n, uint64_t* v) {
	if (n == 0) {
		*v = 0;
		return DM_OK;
	}
	if (r->nacc < n) br_fill(r);
	if (r->nacc >= n) {
		*v = n == 64 ? r->acc : r->acc >> (64 - n);
		r->acc = n == 64 ? 0 : r->acc << n;
		r->nacc -= n;
		return DM_OK;
	}
	// br_fill leaves 57 to 63 bits alone, so a wide read takes what is buffered, then refills
	int hi = r->nacc;
	uint64_t a = hi ? r->acc >> (64 - hi) : 0;
	r->acc = 0;
	r->nacc = 0;
	br_fill(r);
	int lo = n - hi;
	if (r->nacc < lo) return DM_EINVAL;
	uint64_t b = lo == 64 ? r->acc : r->acc >> (64 - lo);
	r->acc = lo == 64 ? 0 : r->acc << lo;
	r->nacc -= lo;
	*v = (hi ? a << lo : 0) | b;
	return DM_OK;
}

static int rice_get_wide(bitr* r, int k, int L, int B, uint64_t* zz) {
	int q = 0;
	for (;;) {
		if (r->nacc == 0) {
			br_fill(r);
			if (r->nacc == 0) return DM_EINVAL;
		}
		uint64_t x = r->acc;
		int ones = ~x ? __builtin_clzll(~x) : 64;
		if (ones > r->nacc) ones = r->nacc;
		int take = ones;
		if (q + take >= L) {
			take = L - q;
			r->acc = take >= 64 ? 0 : r->acc << take;
			r->nacc -= take;
			q = L;
			break;
		}
		if (take < r->nacc) {
			r->acc <<= take + 1;
			r->nacc -= take + 1;
			q += take;
			break;
		}
		r->acc = 0;
		r->nacc = 0;
		q += take;
	}
	if (q == L) return br_get(r, B, zz);
	uint64_t low = 0;
	int rc = br_get(r, k, &low);
	if (rc) return rc;
	*zz = ((uint64_t) q << k) | low;
	return DM_OK;
}

static inline int rice_get_all(bitr* r, int k, int L, int B, uint64_t* zz) {
	if (r->nacc < 40) br_fill(r);
	uint64_t x = r->acc;
	int q = ~x ? __builtin_clzll(~x) : 64;
	int need = q < L ? q + 1 + k : L + B;
	if (need > r->nacc) return rice_get_wide(r, k, L, B, zz);
	if (q < L) {
		uint64_t low = k ? (x << (q + 1)) >> (64 - k) : 0;
		*zz = ((uint64_t) q << k) | low;
	}
	else
		*zz = (x << L) >> (64 - B);
	r->acc = need >= 64 ? 0 : x << need;
	r->nacc -= need;
	return DM_OK;
}

// decode_word with no liveness mask: every byte is live, so the words store straight into the page
static int decode_word_all(
	int pred, const uint8_t* enc, size_t n, const dm_codec_ctx* c, uint8_t* page
) {
	int w = pred == DM_P_W32 ? 4 : 8;
	int nw = DM_PAGE / w, L = w == 4 ? 31 : 63, B = w * 8;
	if (n < 2 || enc[0] != pred) return DM_EINVAL;
	int k = enc[1];
	if (k >= B) return DM_EINVAL;
	bitr r = {.p = enc + 2, .n = n - 2};
	uint64_t prev = prev_word(page, c, 0, w);
	for (int j = 0; j < nw; j++) {
		uint64_t z;
		int rc = rice_get_all(&r, k, L, B, &z);
		if (rc) return rc;
		uint64_t cur = w == 4 ? (uint64_t) (uint32_t) (prev + unzz32(z)) : prev + unzz64(z);
		if (w == 4)
			st32(page + j * 4, (uint32_t) cur);
		else
			st64(page + j * 8, cur);
		prev = cur;
	}
	return (br_pos(&r) + 7) / 8 == n - 2 ? DM_OK : DM_EINVAL;
}

uint8_t* derived_io(void) {
	return io.page;
}

int derived_init(void) {
	return warmed ? DM_OK : warm();
}

static void fill_ctx(dm_codec_ctx* c, uint32_t idx, uint32_t flags) {
	memset(c, 0, sizeof *c);
	c->page = idx;
	c->lag_c = 3;
	if (flags & FLAG_PARENT) c->parent = io.parent;
	if (flags & FLAG_MODULE) c->module = io.module;
}

#ifndef DERIVED_DECODE_ONLY
static uint8_t v2_frame[ENC_MAX];

// the DM anchor index lives here for the length of one pick and is freed when it ends
static unsigned char darena[DM_ARENA] __attribute__((aligned(16)));
static int dheld;

void* dm2_alloc(size_t n) {
	if (dheld || n > sizeof darena) return 0;
	dheld = 1;
	return darena;
}

void dm2_free(void* p) {
	(void) p;
	dheld = 0;
}

uint32_t derived_dm_skipped(void) {
	return (uint32_t) dm2_stats_get()->skipped;
}

uint32_t derived_dm_scratch(void) {
	return (uint32_t) dm2_stats_get()->scratch;
}

// writes a v2 candidate to io.enc only when it is smaller than *bound; the frame is self-checked
static int try_v2(const dm2_cand* k, const dm2_ctx* x, int* bound) {
	int cost = dm2_cost(k, io.page, x);
	if (cost <= 0 || cost >= *bound) return 0;
	int n = dm2_encode(k, io.page, x, v2_frame, sizeof v2_frame);
	if (n <= 0 || n >= *bound) return 0;
	memcpy(io.enc, v2_frame, (size_t) n);
	*bound = n;
	return 1;
}

// the v2 candidates after the v1 catalog. *bound is the best length so far and changes only when
// a v2 frame is smaller, so a page that v2 does not beat keeps its v1 frame.
static int encode_v2(const dm_codec_ctx* c, uint32_t flags, int* bound) {
	dm2_ctx x = {c->module, c->parent, zcb, zdc};
	dm2_cand k = {DM2_XR, DM2_REF_MODULE, 0, 0, 0, 0, 0};
	int won = 0;
	if (c->module) won |= try_v2(&k, &x, bound);
	if (c->parent) {
		k.ref = DM2_REF_PARENT;
		won |= try_v2(&k, &x, bound);
	}
	if (!(flags & FLAG_FAST)) {
		int cnt[256] = {0};
		for (uint32_t i = 0; i < DM_PAGE; i++) cnt[io.page[i]]++;
		int bv = 0;
		for (int v = 1; v < 256; v++)
			if (cnt[v] > cnt[bv]) bv = v;
		k.ref = DM2_REF_CONST;
		k.cv = (uint8_t) bv;
		won |= try_v2(&k, &x, bound);
		dm2_cand w;
		if (dm2_pick_wr(io.page, &x, &w) == DM_OK) won |= try_v2(&w, &x, bound);
		for (int width = 2; width <= 8; width *= 2)
			for (int delta = 0; delta < 2; delta++) {
				dm2_cand s = {DM2_SHUF, DM2_REF_NONE, 0, width, delta, 0, 0};
				won |= try_v2(&s, &x, bound);
			}
		dm2_cand z = {DM2_ZREF, DM2_REF_PARENT, 0, 0, 0, 0, 0};
		if (c->parent) won |= try_v2(&z, &x, bound);
		z.ref = DM2_REF_MODULE;
		if (c->module) won |= try_v2(&z, &x, bound);
		dm2_plan dp;
		dm2_cand d = {DM2_DM, 0, 0, 0, 0, 0, 0, &dp};
		if (dm2_pick_dm(io.page, &x, &dp) == DM_OK) won |= try_v2(&d, &x, bound);
	}
	return won;
}

// bytes written to enc (4 to 4100), or a negative DM_E code
int derived_encode(uint32_t idx, uint32_t flags) {
	soff = 0;
	dm_codec_ctx c;
	fill_ctx(&c, idx, flags);
	const uint8_t* page = io.page;
	facts f;
	facts_init(&f, page, &c);
	int best = DM_P_RAW, bc = NA;
	plan_t bp = {NA, 0};
	#define TRY(id, call)                                                                          \
		if (HAS(id)) {                                                                             \
			plan_t pl;                                                                             \
			if (!(call) && pl.cost < bc) {                                                         \
				bc = pl.cost;                                                                      \
				best = id;                                                                         \
				bp = pl;                                                                           \
			}                                                                                      \
		}
	TRY(DM_P_ZERO, plan_exact_f(DM_P_ZERO, &f, &c, &pl))
	TRY(DM_P_CONST, plan_exact_f(DM_P_CONST, &f, &c, &pl))
	// module and temporal name a reference page, so they compete only when the caller gave one
	if (c.module) TRY(DM_P_MODULE, plan_exact_f(DM_P_MODULE, &f, &c, &pl))
	if (c.parent) TRY(DM_P_TEMPORAL, plan_exact_f(DM_P_TEMPORAL, &f, &c, &pl))
	TRY(DM_P_W32, plan_word_f(DM_P_W32, &f, &c, &pl))
	TRY(DM_P_W64, plan_word_f(DM_P_W64, &f, &c, &pl))
	TRY(DM_P_ZSTD1, plan_zstd(page, 0, &pl))
	#undef TRY
	if (!(flags & FLAG_V1) && encode_v2(&c, flags, &bc)) return (int) bc;
	dm_buf b = {io.enc, 0, ENC_MAX};
	int r;
	switch (best) {
		case DM_P_ZERO:
		case DM_P_CONST:
		case DM_P_MODULE:
		case DM_P_TEMPORAL: r = encode_exact(best, page, &c, &bp, &b); break;
		case DM_P_W32:
		case DM_P_W64: r = encode_word(best, facts_view(&f), &c, &bp, &b); break;
		case DM_P_ZSTD1: {
			uint8_t dst[DM_PAGE + 64];
			size_t z = zstd_view(page, 0, dst, sizeof dst);
			if (!z) return DM_ENOTSUP;
			r = put_header(&b, best, 0);
			if (!r) r = dm_buf_put(&b, dst, z);
			break;
		}
		default: {
			uint8_t h[4] = {(uint8_t) DM_P_RAW, 0, 0, 0};
			r = dm_buf_put(&b, h, 4);
			if (!r) r = dm_buf_put(&b, page, DM_PAGE);
		}
	}
	return r ? r : (int) b.n;
}

// the cost the engine's own codec assigns the member this build picks, for the fidelity replay
int derived_cost(uint32_t idx, uint32_t flags, uint32_t member) {
	soff = 0;
	dm_codec_ctx c;
	fill_ctx(&c, idx, flags);
	return dm_codec_cost((int) member, io.page, &c);
}
#endif

// 0, or a negative DM_E code; a member the build does not carry is DM_EINVAL
int derived_decode(uint32_t n, uint32_t idx, uint32_t flags) {
	soff = 0;
	if (n < 1 || n > ENC_MAX) return DM_EINVAL;
	dm_codec_ctx c;
	fill_ctx(&c, idx, flags);
	const uint8_t* enc = io.enc;
	uint8_t* out = io.out;
	switch (enc[0]) {
		case DM2_XR:
		case DM2_WR:
		case DM2_ZREF:
		case DM2_DM:
		case DM2_SHUF: {
			dm2_ctx x = {c.module, c.parent, zcb, zdc};
			return dm2_decode(enc, n, &x, out);
		}
	}
	if (n < 4) return DM_EINVAL;
	switch (enc[0]) {
		case DM_P_RAW:
			if (n != 4 + (size_t) DM_PAGE) return DM_EINVAL;
			memcpy(out, enc + 4, DM_PAGE);
			return DM_OK;
		case DM_P_ZSTD1: {
			if (!HAS(DM_P_ZSTD1) || !zdc) return DM_EINVAL;
			size_t d = ZSTD_decompressDCtx(zdc, out, DM_PAGE, enc + 4, n - 4);
			return ZSTD_isError(d) || d != DM_PAGE ? DM_EINVAL : DM_OK;
		}
		case DM_P_ZERO:
		case DM_P_CONST:
		case DM_P_MODULE:
		case DM_P_TEMPORAL:
			if (!HAS(enc[0])) return DM_EINVAL;
			if (enc[0] == DM_P_MODULE && !c.module) return DM_EINVAL;
			if (enc[0] == DM_P_TEMPORAL && !c.parent) return DM_EINVAL;
			return decode_exact(enc[0], enc, n, &c, out);
		case DM_P_W32:
		case DM_P_W64:
			if (!HAS(enc[0])) return DM_EINVAL;
			return decode_word_all(enc[0], enc, n, &c, out);
		default: return DM_EINVAL;
	}
}

uint8_t* derived_block_io(void) {
	return blk.in;
}

// decodes the zstd frame of n bytes at the start of the block slab into 64 KiB at its output half
int derived_block_decode(uint32_t n) {
	if (!zdc || n == 0 || n > sizeof blk.in) return DM_EINVAL;
	size_t d = ZSTD_decompressDCtx(zdc, blk.out, sizeof blk.in, blk.in, n);
	return ZSTD_isError(d) || d != sizeof blk.in ? DM_EINVAL : DM_OK;
}

#ifndef DERIVED_DECODE_ONLY
// compresses the 64 KiB page in the slab with zstd at `level`; returns the frame size or a negative
// code
int derived_block_encode(int level) {
	if (!zcb || level < 1 || level > DERIVED_MAX_LEVEL) return DM_EINVAL;
	size_t z = ZSTD_compressCCtx(zcb, blk.out, sizeof blk.out, blk.in, sizeof blk.in, level);
	return ZSTD_isError(z) ? DM_EINVAL : (int) z;
}
#endif

size_t derived_persist_used(void) {
	return poff;
}
size_t derived_scratch_peak(void) {
	return speak;
}
unsigned derived_stack_paint(void) {
	volatile unsigned char probe;
	uintptr_t sp = (uintptr_t) &probe;
	for (uintptr_t a = 16; a + 64 < sp; a++) *(volatile unsigned char*) a = 0xA5;
	return (unsigned) sp;
}
unsigned derived_stack_peak(unsigned top) {
	unsigned a = 16;
	while (a < top && *(volatile unsigned char*) a == 0xA5) a++;
	return top - a;
}
