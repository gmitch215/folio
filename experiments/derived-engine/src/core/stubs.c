#include "dynq.h"
#include "instr.h"
#include "io.h"
#include "stage.h"
#include "util.h"

// weak stand-ins for every function another module owns; the real object overrides them at link
// time
#define WEAK __attribute__((weak))

static int unbuilt(dm_error* err) {
	return dm_err_set(err, DM_ENOTSUP, "not built yet");
}

// #region engine.h

WEAK int dm_static_analyze(const uint8_t* buf, size_t len, dm_static** out, dm_error* err) {
	(void) buf, (void) len, (void) out;
	return unbuilt(err);
}

WEAK void dm_static_free(dm_static* s) {
	(void) s;
}

WEAK int dm_static_to_json(const dm_static* s, dm_buf* out) {
	(void) s, (void) out;
	return DM_ENOTSUP;
}

WEAK int dm_static_runnable(const dm_static* s, char* how, size_t how_len) {
	(void) s;
	if (how_len) how[0] = 0;
	return 0;
}

WEAK const uint32_t* dm_static_minhash(const dm_static* s) {
	(void) s;
	return NULL;
}

WEAK uint64_t dm_static_initial_memory(const dm_static* s) {
	(void) s;
	return 0;
}

WEAK size_t dm_static_segments(const dm_static* s, const dm_seg** segs) {
	(void) s;
	*segs = NULL;
	return 0;
}

WEAK int dm_static_stack_pointer(const dm_static* s, uint64_t* val) {
	(void) s, (void) val;
	return 0;
}

WEAK int dm_static_init_image(
	const uint8_t* buf, size_t len, const dm_static* s, dm_mem* out, dm_error* err
) {
	(void) buf, (void) len, (void) s, (void) out;
	return unbuilt(err);
}

WEAK double dm_minhash_jaccard(const uint32_t* a, const uint32_t* b) {
	(void) a, (void) b;
	return -1.0;
}

WEAK int dm_dyn_run(
	const dm_dyn_cfg* cfg, const char* wasm_path, const char* input_name, dm_dyn_result* res,
	dm_error* err
) {
	(void) cfg, (void) wasm_path, (void) input_name, (void) res;
	return unbuilt(err);
}

WEAK int dm_dyn_kill_stale(const char* docker, long own_pid) {
	(void) docker, (void) own_pid;
	return 0;
}

WEAK void dm_dyn_result_free(dm_dyn_result* r) {
	(void) r;
}

WEAK int dm_dyn_result_to_json(const dm_dyn_result* r, dm_buf* out) {
	(void) r, (void) out;
	return DM_ENOTSUP;
}

WEAK int dm_coredump_load(const char* path, dm_mem* out, dm_error* err) {
	(void) path, (void) out;
	return unbuilt(err);
}

WEAK int dm_alloc_recognize(const dm_mem* m, const dm_static* s, dm_alloc_map* out, dm_error* err) {
	(void) m, (void) s, (void) out;
	return unbuilt(err);
}

WEAK int dm_alloc_recognize_hint(
	const dm_mem* m, const dm_static* s, const dm_alloc_hint* hint, dm_alloc_map* out, dm_error* err
) {
	(void) m, (void) s, (void) hint, (void) out;
	return unbuilt(err);
}

WEAK void dm_alloc_map_free(dm_alloc_map* a) {
	(void) a;
}

WEAK int dm_price_snapshot(
	const dm_price_cfg* cfg, const dm_mem* cur, const dm_mem* parent, const dm_mem* module_img,
	const dm_alloc_map* live, dm_row_sink* rows, dm_sample_sink* samples, dm_price_stats* st,
	dm_error* err
) {
	(void) cfg, (void) cur, (void) parent, (void) module_img, (void) live, (void) rows,
		(void) samples;
	(void) st;
	return unbuilt(err);
}

WEAK int dm_codec_cost(int pred, const uint8_t* page, const dm_codec_ctx* c) {
	(void) pred, (void) page, (void) c;
	return 4100;
}

WEAK int dm_codec_encode(int pred, const uint8_t* page, const dm_codec_ctx* c, dm_buf* out) {
	(void) pred, (void) page, (void) c, (void) out;
	return DM_ENOTSUP;
}

WEAK int dm_codec_decode(
	int pred, const uint8_t* enc, size_t n, const dm_codec_ctx* c, uint8_t* page
) {
	(void) pred, (void) enc, (void) n, (void) c, (void) page;
	return DM_ENOTSUP;
}

// #endregion

// #region io.h

WEAK int dm_corpus_parse(const char* yaml_path, dm_corpus** out, dm_error* err) {
	(void) yaml_path, (void) out;
	return unbuilt(err);
}

WEAK void dm_corpus_free(dm_corpus* c) {
	(void) c;
}

WEAK int dm_resolve_source(
	const dm_source* src, const char* cache_dir, dm_item_emit emit, void* u, dm_error* err
) {
	(void) src, (void) cache_dir, (void) emit, (void) u;
	return unbuilt(err);
}

WEAK int dm_fetch(const dm_fetch_req* req, dm_fetch_res* res, dm_error* err) {
	(void) req, (void) res;
	return unbuilt(err);
}

WEAK int dm_head_size(const char* url, int64_t* size, dm_error* err) {
	(void) url;
	*size = -1;
	return unbuilt(err);
}

WEAK int dm_extract(
	const char* artifact, const char* hint, const char* tmp_dir, int64_t max_bytes,
	dm_wasm_emit emit, void* u, dm_error* err
) {
	(void) artifact, (void) hint, (void) tmp_dir, (void) max_bytes, (void) emit, (void) u;
	return unbuilt(err);
}

WEAK int dm_pack_open(const char* path, int level, dm_pack** out, dm_error* err) {
	(void) path, (void) level, (void) out;
	return unbuilt(err);
}

WEAK int dm_pack_add(
	dm_pack* p, const char* name, const uint8_t* buf, size_t len, const char* extra,
	uint64_t* offset, uint64_t* clen, dm_error* err
) {
	(void) p, (void) name, (void) buf, (void) len, (void) extra, (void) offset, (void) clen;
	return unbuilt(err);
}

WEAK uint64_t dm_pack_bytes(const dm_pack* p) {
	(void) p;
	return 0;
}

WEAK int dm_pack_seal(dm_pack* p, dm_error* err) {
	(void) p;
	return unbuilt(err);
}

WEAK int dm_r2_init(dm_r2* r, dm_error* err) {
	(void) r;
	return unbuilt(err);
}

WEAK int dm_r2_put_verified(
	const dm_r2* r, const char* key, const char* file, const char* meta, char md5_hex[33],
	dm_error* err
) {
	(void) r, (void) key, (void) file, (void) meta, (void) md5_hex;
	return unbuilt(err);
}

WEAK int dm_r2_head(const dm_r2* r, const char* key, int64_t* size, char etag[65], dm_error* err) {
	(void) r, (void) key, (void) size, (void) etag;
	return unbuilt(err);
}

WEAK int dm_r2_get_range_rate(
	const dm_r2* r, const char* key, uint64_t off, uint64_t len, int64_t rate, dm_buf* out,
	dm_error* err
) {
	(void) r, (void) key, (void) off, (void) len, (void) rate, (void) out;
	return unbuilt(err);
}

WEAK int dm_r2_get_range(
	const dm_r2* r, const char* key, uint64_t off, uint64_t len, dm_buf* out, dm_error* err
) {
	(void) r, (void) key, (void) off, (void) len, (void) out;
	return unbuilt(err);
}

// #endregion

// #region periodic entry points (engine.h)

WEAK int dm_discovery_tick(const char* root, int lab, dm_error* err) {
	(void) root, (void) lab;
	return unbuilt(err);
}

WEAK int dm_discovery_turn(const char* root, dm_error* err) {
	(void) root;
	return unbuilt(err);
}

WEAK void dm_discovery_set_shares(int residual, int access, int mutation) {
	(void) residual, (void) access, (void) mutation;
}

WEAK int dm_discovery_suspend(dm_error* err) {
	(void) err;
	return DM_OK;
}

WEAK int dm_wasm_instrument_access(
	const uint8_t* in, size_t n, dm_buf* out, dm_instr_info* info, dm_error* err
) {
	(void) in, (void) n, (void) out, (void) info;
	return unbuilt(err);
}

WEAK int dm_wasm_instrument_access_opts(
	const uint8_t* in, size_t n, dm_buf* out, dm_instr_info* info, const dm_instr_opts* opts,
	dm_error* err
) {
	(void) in, (void) n, (void) out, (void) info, (void) opts;
	return unbuilt(err);
}

WEAK void dm_instr_info_free(dm_instr_info* info) {
	(void) info;
}

WEAK int dm_analysis_run(const char* rows_dir, const char* out_json, dm_error* err) {
	(void) rows_dir, (void) out_json;
	return unbuilt(err);
}

WEAK int dm_codegen_probe(
	const char* node, const char* script, const char* wasm, const char* mode, uint64_t as_bytes,
	dm_buf* out, dm_error* err
) {
	(void) node, (void) script, (void) wasm, (void) mode, (void) as_bytes, (void) out;
	return unbuilt(err);
}

// #endregion
