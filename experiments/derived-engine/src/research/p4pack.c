#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p4pack.h"
#include "util.h"
#include "zstd.h"

#define P4_MIN 16
#define P4_PAGE 4096
#define P4_CHAIN_CAP 64
#define P4_PRIME 0x100000001b3ULL
#define P4_HIST 8
#define P4_TOP 20
#define P4_MAX_WLOG 27

// #region rolling hash and corpus index

// P4_PRIME^(P4_MIN - 1): the weight of the byte that leaves a window
static uint64_t out_weight(void) {
	uint64_t w = 1;
	for (int i = 0; i < P4_MIN - 1; i++) w *= P4_PRIME;
	return w;
}

static uint64_t win_hash(const uint8_t* p) {
	uint64_t h = 0;
	for (int i = 0; i < P4_MIN; i++) h = h * P4_PRIME + p[i];
	return h;
}

static uint64_t roll(uint64_t h, uint8_t out, uint8_t in, uint64_t w) {
	return (h - (uint64_t) out * w) * P4_PRIME + in;
}

// one repeated byte (zero pages, fill): every pack copy of it is a candidate, so it is not matched
static int uniform16(const uint8_t* p) {
	for (int i = 1; i < P4_MIN; i++)
		if (p[i] != p[0]) return 0;
	return 1;
}

static uint32_t bucket(uint64_t h, uint32_t hbits) {
	return (uint32_t) ((h * 0x9E3779B97F4A7C15ULL) >> (64 - hbits));
}

// the artifact holding corpus position q; artifacts are sorted by base
static uint32_t art_of(const dm_p4_corpus* c, uint32_t q) {
	uint32_t lo = 0, hi = c->nart - 1;
	while (lo < hi) {
		uint32_t mid = lo + (hi - lo + 1) / 2;
		if (c->art[mid].base <= q)
			lo = mid;
		else
			hi = mid - 1;
	}
	return lo;
}

int dm_p4_corpus_add(dm_p4_corpus* c, const char* name, const uint8_t* data, size_t len) {
	if ((uint64_t) c->n + len >= UINT32_MAX) return -1;
	if (c->n + len > c->cap) {
		size_t cap = c->cap ? c->cap : (size_t) 1 << 20;
		while (cap < c->n + len) cap *= 2;
		uint8_t* b = realloc(c->buf, cap);
		if (!b) return -1;
		c->buf = b;
		c->cap = cap;
	}
	if (c->nart == c->capart) {
		uint32_t cap = c->capart ? c->capart * 2 : 64;
		dm_p4_art* a = realloc(c->art, (size_t) cap * sizeof *a);
		if (!a) return -1;
		c->art = a;
		c->capart = cap;
	}
	char* dup = strdup(name);
	if (!dup) return -1;
	if (len) memcpy(c->buf + c->n, data, len);
	c->art[c->nart++] = (dm_p4_art){.name = dup, .base = c->n, .len = (uint32_t) len};
	c->n += (uint32_t) len;
	return 0;
}

// windows are indexed only when they lie inside one artifact, so no match crosses a boundary
int dm_p4_corpus_index(dm_p4_corpus* c) {
	c->hbits = 10;
	while (c->hbits < 30 && ((uint64_t) 1 << c->hbits) < c->n) c->hbits++;
	c->head = calloc((size_t) 1 << c->hbits, sizeof *c->head);
	c->next = calloc(c->n ? c->n : 1, sizeof *c->next);
	if (!c->head || !c->next) return -1;
	uint64_t w = out_weight();
	for (uint32_t a = 0; a < c->nart; a++) {
		uint32_t base = c->art[a].base, end = base + c->art[a].len;
		if (end - base < P4_MIN) continue;
		uint64_t h = win_hash(c->buf + base);
		for (uint32_t p = base;; p++) {
			if (!uniform16(c->buf + p)) {
				uint32_t b = bucket(h, c->hbits);
				c->next[p] = c->head[b];
				c->head[b] = p + 1;
			}
			if (p + P4_MIN + 1 > end) break;
			h = roll(h, c->buf[p], c->buf[p + P4_MIN], w);
		}
	}
	return 0;
}

void dm_p4_corpus_free(dm_p4_corpus* c) {
	for (uint32_t a = 0; a < c->nart; a++) free(c->art[a].name);
	free(c->art);
	free(c->buf);
	free(c->head);
	free(c->next);
	memset(c, 0, sizeof *c);
}

// #endregion

// #region scan

static int push(dm_p4_matches* o, dm_p4_match m) {
	if (o->n == o->cap) {
		size_t cap = o->cap ? o->cap * 2 : 256;
		dm_p4_match* p = realloc(o->m, cap * sizeof *p);
		if (!p) return -1;
		o->m = p;
		o->cap = cap;
	}
	o->m[o->n++] = m;
	return 0;
}

void dm_p4_matches_free(dm_p4_matches* out) {
	free(out->m);
	memset(out, 0, sizeof *out);
}

// greedy left to right: at each position take the longest copy among the newest candidates
int dm_p4_scan(const dm_p4_corpus* c, const uint8_t* img, size_t n, dm_p4_matches* out) {
	if ((uint64_t) n >= UINT32_MAX) return -1;
	uint64_t w = out_weight(), h = 0;
	int rolling = 0;
	size_t pos = 0;
	while (pos + P4_MIN <= n) {
		if (!rolling) {
			h = win_hash(img + pos);
			rolling = 1;
		}
		uint32_t best = 0, bestq = 0, seen = 0;
		uint32_t e = uniform16(img + pos) ? 0 : c->head[bucket(h, c->hbits)];
		for (; e; e = c->next[e - 1]) {
			if (seen == P4_CHAIN_CAP) {
				out->cap_hits++;
				break;
			}
			seen++;
			uint32_t q = e - 1;
			if (memcmp(img + pos, c->buf + q, P4_MIN)) continue;
			uint32_t a = art_of(c, q), end = c->art[a].base + c->art[a].len;
			uint32_t len = P4_MIN;
			while (pos + len < n && q + len < end && img[pos + len] == c->buf[q + len]) len++;
			if (len > best) {
				best = len;
				bestq = q;
			}
		}
		if (best >= P4_MIN) {
			uint32_t a = art_of(c, bestq);
			dm_p4_match m = {
				.art = a, .off = bestq - c->art[a].base, .len = best, .pos = (uint32_t) pos
			};
			if (push(out, m)) return -1;
			pos += best;
			rolling = 0;
		}
		else {
			if (pos + P4_MIN < n) h = roll(h, img[pos], img[pos + P4_MIN], w);
			pos++;
		}
	}
	return 0;
}

// #endregion

// #region cost model

static size_t varint_len(uint64_t v) {
	size_t k = 1;
	while (v >= 0x80) {
		v >>= 7;
		k++;
	}
	return k;
}

size_t dm_p4_ref_bytes(uint32_t art, uint32_t off, uint32_t len) {
	return varint_len(art) + varint_len(off) + varint_len(len) + 1;
}

// #endregion

// #region zstd baselines

// whole buffer, long-distance matching with a window that covers it
static size_t zstd_whole(const uint8_t* src, size_t n, int level, uint8_t* dst, size_t cap) {
	if (n > ((size_t) 1 << P4_MAX_WLOG)) return 0;
	ZSTD_CCtx* cctx = ZSTD_createCCtx();
	if (!cctx) return 0;
	int wlog = 10;
	while (wlog < P4_MAX_WLOG && ((size_t) 1 << wlog) < n) wlog++;
	size_t r = ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, level);
	if (!ZSTD_isError(r)) r = ZSTD_CCtx_setParameter(cctx, ZSTD_c_enableLongDistanceMatching, 1);
	if (!ZSTD_isError(r)) r = ZSTD_CCtx_setParameter(cctx, ZSTD_c_windowLog, wlog);
	if (!ZSTD_isError(r)) r = ZSTD_compress2(cctx, dst, cap, src, n);
	ZSTD_freeCCtx(cctx);
	return ZSTD_isError(r) ? 0 : r;
}

// each 4 KiB page alone at level 1 (the catalog's unit)
static size_t zstd_pages(const uint8_t* img, size_t n, uint8_t* dst, size_t cap) {
	size_t total = 0;
	for (size_t off = 0; off < n; off += P4_PAGE) {
		size_t len = n - off < P4_PAGE ? n - off : P4_PAGE;
		size_t r = ZSTD_compress(dst, cap, img + off, len, 1);
		if (ZSTD_isError(r)) return 0;
		total += r;
	}
	return total;
}

// #endregion

// #region packstrings command

typedef struct p4_img {
	char *chain, *image;
	uint64_t n, matched, uniform, nmatch, cap_hits;
	uint64_t hist_n[P4_HIST], hist_b[P4_HIST];
	uint64_t refs, gap, resid, resid_z, coded, coded_gap, b1, b2_3, b2_19;
	double secs;
} p4_img;

static const char* const HIST_NAME[P4_HIST] = {"16-31",   "32-63",    "64-127",    "128-255",
											   "256-511", "512-1023", "1024-4095", "4096+"};

static int hist_bucket(uint32_t len) {
	static const uint32_t lim[P4_HIST - 1] = {32, 64, 128, 256, 512, 1024, 4096};
	int b = 0;
	while (b < P4_HIST - 1 && len >= lim[b]) b++;
	return b;
}

static int image_stats(
	const dm_p4_corpus* c, const uint8_t* img, size_t n, p4_img* r, uint64_t* art_bytes
) {
	double t0 = dm_mono();
	dm_p4_matches ms = {0};
	int rc = -1;
	uint8_t* resid = malloc(n ? n : 1);
	size_t cap = ZSTD_compressBound(n + P4_PAGE);
	uint8_t* dst = malloc(cap);
	if (!resid || !dst || dm_p4_scan(c, img, n, &ms)) goto out;
	size_t rn = 0, prev = 0;
	for (size_t i = 0; i < ms.n; i++) {
		dm_p4_match* m = &ms.m[i];
		if (memcmp(img + m->pos, c->buf + c->art[m->art].base + m->off, m->len)) goto out;
		size_t gap = m->pos - prev;
		memcpy(resid + rn, img + prev, gap);
		rn += gap;
		prev = m->pos + m->len;
		r->refs += dm_p4_ref_bytes(m->art, m->off, m->len);
		r->gap += varint_len(gap);
		r->matched += m->len;
		art_bytes[m->art] += m->len;
		int b = hist_bucket(m->len);
		r->hist_n[b]++;
		r->hist_b[b] += m->len;
	}
	memcpy(resid + rn, img + prev, n - prev);
	rn += n - prev;
	for (size_t i = 0, j; i < n; i = j) {
		for (j = i + 1; j < n && img[j] == img[i]; j++);
		if (j - i >= P4_MIN) r->uniform += j - i;
	}
	r->n = n;
	r->nmatch = ms.n;
	r->cap_hits = ms.cap_hits;
	r->resid = rn;
	r->resid_z = zstd_whole(resid, rn, 19, dst, cap);
	r->b1 = zstd_pages(img, n, dst, ZSTD_compressBound(P4_PAGE));
	r->b2_3 = zstd_whole(img, n, 3, dst, cap);
	r->b2_19 = zstd_whole(img, n, 19, dst, cap);
	if (!r->resid_z || !r->b1 || !r->b2_3 || !r->b2_19) goto out;
	r->coded = r->refs + r->resid_z;
	r->coded_gap = r->coded + r->gap;
	r->secs = dm_mono() - t0;
	rc = 0;
out:
	dm_p4_matches_free(&ms);
	free(resid);
	free(dst);
	return rc;
}

static void json_str(FILE* f, const char* s) {
	fputc('"', f);
	for (; *s; s++) {
		if (*s == '"' || *s == '\\') fputc('\\', f);
		fputc(*s, f);
	}
	fputc('"', f);
}

static int cmp_str(const void* a, const void* b) {
	return strcmp(*(char* const*) a, *(char* const*) b);
}

static int cmp_double(const void* a, const void* b) {
	double x = *(const double*) a, y = *(const double*) b;
	return (x > y) - (x < y);
}

static double median(double* v, size_t n) {
	qsort(v, n, sizeof *v, cmp_double);
	return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

typedef struct p4_top {
	uint64_t bytes;
	uint32_t art;
} p4_top;

static int cmp_top(const void* a, const void* b) {
	const p4_top *x = a, *y = b;
	if (x->bytes != y->bytes) return x->bytes > y->bytes ? -1 : 1;
	return (x->art > y->art) - (x->art < y->art);
}

static const char* opt_val(int argc, char** argv, const char* flag) {
	for (int i = 0; i < argc - 1; i++)
		if (strcmp(argv[i], flag) == 0) return argv[i + 1];
	return NULL;
}

int dm_p4_load_pack(dm_p4_corpus* c, const char* dir) {
	dm_error err = {0};
	char path[PATH_MAX];
	dm_buf raw = {0}, tsv = {0};
	snprintf(path, sizeof path, "%s/raw.bin", dir);
	if (dm_read_file(path, &raw, 0, &err)) goto fail;
	snprintf(path, sizeof path, "%s/raw.tsv", dir);
	if (dm_read_file(path, &tsv, 0, &err)) goto fail;
	size_t i = 0;
	while (i < tsv.n) {
		const uint8_t* nl = memchr(tsv.p + i, '\n', tsv.n - i);
		size_t end = nl ? (size_t) (nl - tsv.p) : tsv.n;
		char* ln = strndup((const char*) tsv.p + i, end - i);
		char *tab = ln ? strchr(ln, '\t') : NULL, *p = NULL, *q = NULL;
		unsigned long long off = 0, len = 0;
		if (tab) {
			*tab = 0;
			off = strtoull(tab + 1, &p, 10);
			len = p && *p == '\t' ? strtoull(p + 1, &q, 10) : 0;
		}
		if (!tab || !p || *p != '\t' || !q || *q || off + len > raw.n) {
			free(ln);
			fprintf(stderr, "raw.tsv: bad line at byte %zu\n", i);
			goto fail;
		}
		int rc = dm_p4_corpus_add(c, ln, raw.p + off, (size_t) len);
		free(ln);
		if (rc) goto fail;
		i = end + 1;
	}
	free(raw.p);
	free(tsv.p);
	return 0;
fail:
	if (err.msg[0]) fprintf(stderr, "%s\n", err.msg);
	free(raw.p);
	free(tsv.p);
	return -1;
}

int dm_p4_packstrings_main(int argc, char** argv) {
	const char* module = opt_val(argc, argv, "--module");
	const char* out = opt_val(argc, argv, "--out");
	const char* pack_dir = NULL;
	char** chains = calloc((size_t) argc, sizeof *chains);
	int nchain = 0;
	for (int i = 2; i < argc; i++) {
		if (!strncmp(argv[i], "--", 2)) {
			i++;
			continue;
		}
		if (!pack_dir)
			pack_dir = argv[i];
		else
			chains[nchain++] = argv[i];
	}
	if (argc < 4 || !pack_dir || nchain == 0 || !module || !out) {
		fprintf(
			stderr, "usage: derived p4 packstrings <pack-dir> <chain-dir>... "
					"--module <wasm> --out <json>\n"
		);
		free(chains);
		return 1;
	}
	dm_p4_corpus c = {0};
	dm_error err = {0};
	int rc = 1;
	p4_img* imgs = NULL;
	size_t nimg = 0, capimg = 0;
	uint64_t* art_bytes = NULL;
	dm_buf mod = {0};
	if (dm_p4_load_pack(&c, pack_dir)) goto out_corpus;
	if (dm_read_file(module, &mod, 0, &err)) {
		fprintf(stderr, "%s\n", err.msg);
		free(mod.p);
		goto out_corpus;
	}
	const char* mbase = strrchr(module, '/');
	char mname[PATH_MAX];
	snprintf(mname, sizeof mname, "module:%s", mbase ? mbase + 1 : module);
	int added = dm_p4_corpus_add(&c, mname, mod.p, mod.n);
	free(mod.p);
	if (added || dm_p4_corpus_index(&c)) {
		fprintf(stderr, "corpus: out of memory\n");
		goto out_corpus;
	}
	uint32_t pack_members = c.nart - 1;
	art_bytes = calloc(c.nart, sizeof *art_bytes);
	if (!art_bytes) goto out_corpus;
	for (int k = 0; k < nchain; k++) {
		char* dir = strdup(chains[k]);
		size_t dl = strlen(dir);
		while (dl > 1 && dir[dl - 1] == '/') dir[--dl] = 0;
		const char* cbase = strrchr(dir, '/');
		cbase = cbase ? cbase + 1 : dir;
		DIR* d = opendir(dir);
		if (!d) {
			fprintf(stderr, "%s: %s\n", dir, strerror(errno));
			free(dir);
			goto out_corpus;
		}
		size_t nm = 0, capm = 0;
		char** names = NULL;
		struct dirent* de;
		while ((de = readdir(d))) {
			size_t l = strlen(de->d_name);
			if (l < 5 || strcmp(de->d_name + l - 4, ".mem")) continue;
			if (nm == capm) {
				capm = capm ? capm * 2 : 64;
				char** grown = realloc(names, capm * sizeof *names);
				if (!grown) goto out_corpus;
				names = grown;
			}
			names[nm++] = strdup(de->d_name);
		}
		closedir(d);
		qsort(names, nm, sizeof *names, cmp_str);
		for (size_t j = 0; j < nm; j++) {
			char ipath[PATH_MAX];
			snprintf(ipath, sizeof ipath, "%s/%s", dir, names[j]);
			dm_buf img = {0};
			if (dm_read_file(ipath, &img, 0, &err)) {
				fprintf(stderr, "%s\n", err.msg);
				goto out_corpus;
			}
			if (nimg == capimg) {
				capimg = capimg ? capimg * 2 : 64;
				imgs = realloc(imgs, capimg * sizeof *imgs);
			}
			p4_img* r = &imgs[nimg];
			memset(r, 0, sizeof *r);
			r->chain = strdup(cbase);
			r->image = strdup(names[j]);
			int ok = image_stats(&c, img.p, img.n, r, art_bytes);
			free(img.p);
			if (ok) {
				fprintf(stderr, "%s/%s: image_stats failed\n", cbase, names[j]);
				goto out_corpus;
			}
			fprintf(
				stderr, "%s %s coverage %.4f coded %llu b2_19 %llu (%.1fs)\n", cbase, names[j],
				(double) r->matched / (double) r->n, (unsigned long long) r->coded,
				(unsigned long long) r->b2_19, r->secs
			);
			nimg++;
		}
		for (size_t j = 0; j < nm; j++) free(names[j]);
		free(names);
		free(dir);
	}
	char* jb = NULL;
	size_t jn = 0;
	FILE* f = open_memstream(&jb, &jn);
	if (!f) goto out_corpus;
	fprintf(
		f, "{\n\"regime\": \"byte-exact; windows of one repeated byte are not matched; "
		   "live-byte-exact not run\",\n"
	);
	fprintf(f, "\"min_match\": %d, \"chain_cap\": %d,\n", P4_MIN, P4_CHAIN_CAP);
	fprintf(f, "\"pack_dir\": ");
	json_str(f, pack_dir);
	fprintf(f, ", \"pack_members\": %u, \"module\": ", pack_members);
	json_str(f, mname);
	fprintf(f, ", \"corpus_bytes\": %u, \"hash_bits\": %u,\n\"images\": [\n", c.n, c.hbits);
	for (size_t i = 0; i < nimg; i++) {
		p4_img* r = &imgs[i];
		fprintf(f, "{\"chain\": ");
		json_str(f, r->chain);
		fprintf(f, ", \"image\": ");
		json_str(f, r->image);
		fprintf(
			f,
			", \"bytes\": %llu, \"matched\": %llu, \"coverage\": %.6f, \"matches\": %llu,"
			" \"cap_hits\": %llu, \"uniform_run_bytes\": %llu,\n",
			(unsigned long long) r->n, (unsigned long long) r->matched,
			(double) r->matched / (double) r->n, (unsigned long long) r->nmatch,
			(unsigned long long) r->cap_hits, (unsigned long long) r->uniform
		);
		fprintf(f, " \"hist\": [");
		for (int b = 0; b < P4_HIST; b++)
			fprintf(
				f, "%s{\"bucket\": \"%s\", \"matches\": %llu, \"bytes\": %llu}", b ? ", " : "",
				HIST_NAME[b], (unsigned long long) r->hist_n[b], (unsigned long long) r->hist_b[b]
			);
		fprintf(
			f,
			"],\n \"refs_bytes\": %llu, \"gap_varint_bytes\": %llu, "
			"\"residual_bytes\": %llu, \"residual_zstd19\": %llu,\n"
			" \"coded_spec\": %llu, \"coded_with_gap\": %llu,\n"
			" \"b1_zstd1_pages\": %llu, \"b2_zstd3\": %llu, \"b2_zstd19\": %llu,\n"
			" \"coded_spec_over_b1\": %.6f, \"coded_spec_over_b2_19\": %.6f,"
			" \"secs\": %.2f}%s\n",
			(unsigned long long) r->refs, (unsigned long long) r->gap,
			(unsigned long long) r->resid, (unsigned long long) r->resid_z,
			(unsigned long long) r->coded, (unsigned long long) r->coded_gap,
			(unsigned long long) r->b1, (unsigned long long) r->b2_3, (unsigned long long) r->b2_19,
			(double) r->coded / (double) r->b1, (double) r->coded / (double) r->b2_19, r->secs,
			i + 1 < nimg ? "," : ""
		);
	}
	fprintf(f, "],\n\"chains\": [\n");
	size_t i = 0, nc = 0;
	while (i < nimg) {
		size_t j = i;
		while (j < nimg && !strcmp(imgs[j].chain, imgs[i].chain)) j++;
		size_t m = j - i;
		double *cov = malloc(m * sizeof *cov), *cb1 = malloc(m * sizeof *cb1);
		double *cb2 = malloc(m * sizeof *cb2), *cg = malloc(m * sizeof *cg);
		for (size_t k = 0; k < m; k++) {
			p4_img* r = &imgs[i + k];
			cov[k] = (double) r->matched / (double) r->n;
			cb1[k] = (double) r->coded / (double) r->b1;
			cb2[k] = (double) r->coded / (double) r->b2_19;
			cg[k] = (double) r->coded_gap / (double) r->b2_19;
		}
		fprintf(f, "%s{\"chain\": ", nc ? ",\n" : "");
		json_str(f, imgs[i].chain);
		fprintf(
			f,
			", \"images\": %zu, \"median_coverage\": %.6f,"
			" \"median_coded_over_b1\": %.6f, \"median_coded_over_b2_19\": %.6f,"
			" \"median_coded_with_gap_over_b2_19\": %.6f}",
			m, median(cov, m), median(cb1, m), median(cb2, m), median(cg, m)
		);
		free(cov);
		free(cb1);
		free(cb2);
		free(cg);
		nc++;
		i = j;
	}
	fprintf(f, "\n],\n\"top_artifacts\": [\n");
	p4_top* top = malloc(c.nart * sizeof *top);
	for (uint32_t a = 0; a < c.nart; a++) top[a] = (p4_top){.bytes = art_bytes[a], .art = a};
	qsort(top, c.nart, sizeof *top, cmp_top);
	uint32_t nt = c.nart < P4_TOP ? c.nart : P4_TOP;
	for (uint32_t a = 0; a < nt; a++) {
		fprintf(f, "%s{\"artifact\": ", a ? ",\n" : "");
		json_str(f, c.art[top[a].art].name);
		fprintf(
			f, ", \"id\": %u, \"matched_bytes\": %llu}", top[a].art,
			(unsigned long long) top[a].bytes
		);
	}
	fprintf(f, "\n]\n}\n");
	free(top);
	fclose(f);
	if (dm_write_file(out, jb, jn, &err)) {
		fprintf(stderr, "%s\n", err.msg);
		free(jb);
		goto out_corpus;
	}
	free(jb);
	rc = 0;
out_corpus:
	dm_p4_corpus_free(&c);
	for (size_t i2 = 0; i2 < nimg; i2++) {
		free(imgs[i2].chain);
		free(imgs[i2].image);
	}
	free(imgs);
	free(art_bytes);
	free(chains);
	return rc;
}

// #endregion
