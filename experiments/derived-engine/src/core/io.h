#ifndef DM_IO_H
#define DM_IO_H

#include "engine.h"

// #region corpus

typedef struct dm_kv {
	const char* key;
	const char* val; // scalars as text; lists joined by '\n'; maps as "k=v\n" lines
} dm_kv;

typedef struct dm_source {
	char id[96];
	char kind[32];
	char domain[32];
	int tier;
	int64_t expect;
	char license[128];
	char lineage[16]; // "package", "repo", "none": how family lineage is declared
	size_t nkv;
	dm_kv* kv;          // every other key of the stanza, validated per kind
	char base_dir[512]; // directory of the yaml (for relative `file:` paths)
} dm_source;

typedef struct dm_corpus {
	char id[96];
	int version;
	int64_t max_bytes;
	size_t nsources;
	dm_source* sources;
	char sha256[65]; // of the yaml bytes
	void* arena;
} dm_corpus;

// parses and validates; unknown keys and unknown kinds are DM_EINVAL with the line number
int dm_corpus_parse(const char* yaml_path, dm_corpus** out, dm_error* err);
void dm_corpus_free(dm_corpus* c);
// the source's own max_bytes when it sets one, else dflt (the corpus default); callers pass the
// result to dm_fetch and dm_extract
int64_t dm_source_max_bytes(const dm_source* s, int64_t dflt);

// #endregion

// #region resolve and fetch

typedef struct dm_item {
	char url[2048];
	int64_t expect_size;   // -1 unknown
	char lineage_key[256]; // e.g. npm package name or github repo; "" for none
	char hint[64];         // "wasm", "archive", "tarball", "js" (what extraction should do)
} dm_item;

typedef int (*dm_item_emit)(void* u, const dm_item* it);

// lists items for a source without downloading artifacts; `cache_dir` holds API responses
int dm_resolve_source(
	const dm_source* src, const char* cache_dir, dm_item_emit emit, void* u, dm_error* err
);

typedef struct dm_fetch_req {
	const char* url;
	const char* dest; // file to write (created by fetch, registered by the caller)
	int64_t max_bytes;
	int64_t rate_bytes_s; // curl --limit-rate
	int timeout_s;
	int take_net_lock; // 1: hold dm_net_lock_path() for the transfer
} dm_fetch_req;

typedef struct dm_fetch_res {
	int http_status;
	int64_t bytes;
	char sha256[65];
	double seconds;
} dm_fetch_res;

int dm_fetch(const dm_fetch_req* req, dm_fetch_res* res, dm_error* err);
int dm_head_size(const char* url, int64_t* size, dm_error* err); // Content-Length or -1

// #endregion

// #region extract

// called once per WebAssembly binary found (raw file, archive member, base64 run, data URI)
typedef int (*dm_wasm_emit)(void* u, const uint8_t* buf, size_t len, const char* origin);

// tmp_dir is a fresh directory under ROOT/spool/tmp created by the caller; extract writes only
// there
int dm_extract(
	const char* artifact, const char* hint, const char* tmp_dir, int64_t max_bytes,
	dm_wasm_emit emit, void* u, dm_error* err
);

// #endregion

// #region packs and R2

typedef struct dm_pack dm_pack; // concatenated independent zstd frames + TSV index

int dm_pack_open(const char* path, int level, dm_pack** out, dm_error* err);
// appends one frame; returns offset and compressed length; `extra` is one more TSV column or ""
int dm_pack_add(
	dm_pack* p, const char* name, const uint8_t* buf, size_t len, const char* extra,
	uint64_t* offset, uint64_t* clen, dm_error* err
);
uint64_t dm_pack_bytes(const dm_pack* p);
// writes <path>.idx.tsv.zst next to the pack and closes both
int dm_pack_seal(dm_pack* p, dm_error* err);

typedef struct dm_r2 {
	char endpoint[256]; // built from CLOUDFLARE_ACCOUNT_ID at runtime, never persisted
	char bucket[64];    // "folio"
	char prefix[128];   // "derived/v1/"
	// files over multipart_min go up in part_bytes parts, each retried on its own: single PUTs of
	// 500 MB shards lost the connection often enough to fail 5 attempts (2026-11-27)
	int64_t multipart_min, part_bytes;
	// first wait between ranged GET tries, doubled each try (5 s by default, 0 in tests)
	int retry_s;
	// credentials are read from the environment at call time and passed to curl on stdin
} dm_r2;

#define R2_GET_TRIES 3

int dm_r2_init(dm_r2* r, dm_error* err); // fails if any env var is missing (names only in errors)
// every key below is a full object key that starts with r->prefix ("derived/v1/"); [A-Za-z0-9._/-],
// no ".." PUT with Content-MD5 and x-amz-meta-* labels ("k=v\n" lines), then HEAD-verify size and
// ETag
int dm_r2_put_verified(
	const dm_r2* r, const char* key, const char* file, const char* meta, char md5_hex[33],
	dm_error* err
);
int dm_r2_head(const dm_r2* r, const char* key, int64_t* size, char etag[65], dm_error* err);
// ranged GET of one pack frame into memory (for reprocess)
int dm_r2_get_range(
	const dm_r2* r, const char* key, uint64_t off, uint64_t len, dm_buf* out, dm_error* err
);
// the same with curl --limit-rate (bytes per second; 0 for none)
int dm_r2_get_range_rate(
	const dm_r2* r, const char* key, uint64_t off, uint64_t len, int64_t rate, dm_buf* out,
	dm_error* err
);

// #endregion

#endif
