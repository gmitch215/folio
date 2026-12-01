#ifndef DM_CODEC2_H
#define DM_CODEC2_H

#include <stddef.h>
#include <stdint.h>

#include "engine.h"
#include "zstd.h"

// v2 members. Their ids sit above DM_P_RAW so dm_pred and DM_NPRED keep their values.
enum dm2_member
{
	DM2_XR = 34,   // exact reference plus exceptions
	DM2_WR = 35,   // word residuals
	DM2_ZREF = 36, // zstd with the module or parent page as a prefix
	DM2_DM = 37,   // displaced match: copies from the parent or module space, then exceptions
	DM2_SHUF = 40  // byte-plane shuffle, then zstd
};

// what an XR or WR frame codes against; a WR frame's base is NONE, MODULE or PARENT
enum dm2_ref
{
	DM2_REF_NONE,
	DM2_REF_MODULE,
	DM2_REF_PARENT,
	DM2_REF_CONST
};

#define DM2_MAX_OPS 32            // copy ops in one DM frame
#define DM2_BUCKET_CAP 64         // windows kept per index bucket
#define DM2_INDEX_MAX (16u << 20) // scratch bytes an anchor index may take

// a source a DM op copies from: len bytes at p, with the page sitting at byte pos of them. An op's
// offset is the source start minus (pos + the page offset of the copy). A space with p NULL is the
// page itself (parent or module, DM_PAGE bytes, pos 0).
typedef struct dm2_space {
	const uint8_t* p;
	size_t len;
	size_t pos;
} dm2_space;

// the pages a frame may use, plus the zstd contexts for the zstd members. A caller without a
// zstd context gets DM_EINVAL for ZREF and SHUF, never a fallback. space[0] is the parent space and
// space[1] the module space for DM ops; they default to the parent and module pages.
typedef struct dm2_ctx {
	const uint8_t* module; // page or NULL
	const uint8_t* parent; // page or NULL
	ZSTD_CCtx* zc;
	ZSTD_DCtx* zd;
	dm2_space space[2];
} dm2_ctx;

// one copy of a DM frame: len bytes at page offset dst, from space src (0 parent, 1 module) at
// offset off from the same position
typedef struct dm2_op {
	uint16_t dst;
	uint16_t len;
	int32_t off;
	uint8_t src;
} dm2_op;

// ops in increasing, non-overlapping dst order, and what the bytes they leave are coded against
// (a DM2_REF_MODULE, PARENT or CONST page, as XR codes them)
typedef struct dm2_plan {
	int nops;
	int ref;
	uint8_t cv;
	dm2_op op[DM2_MAX_OPS];
} dm2_plan;

// one candidate: a member and the parameters it takes; unused fields are ignored. SHUF takes
// width 2, 4 or 8 and op 0 or 1 (delta planes); ZREF takes ref MODULE or PARENT; DM takes plan.
typedef struct dm2_cand {
	int member;           // enum dm2_member
	int ref;              // enum dm2_ref: XR reference, WR base, ZREF prefix
	uint8_t cv;           // the constant for DM2_REF_CONST
	int width;            // WR and SHUF word width: 1, 2, 4 or 8
	int op;               // WR: 0 subtract, 1 xor; SHUF: 1 takes differences within each plane
	int pred;             // WR: 1 order 1, 2 order 2, 3 order 3, 4 Fibonacci
	int lag;              // WR: word lag from the allowed set for the width
	const dm2_plan* plan; // DM: the ops, from dm2_pick_dm
} dm2_cand;

// what the DM encoder's anchor index cost; reset with dm2_stats_reset
typedef struct dm2_stats {
	uint64_t builds;  // indexes built
	uint64_t skipped; // pages that got no DM because the index would not fit or not allocate
	uint64_t capped;  // windows dropped by the bucket cap
	size_t scratch;   // bytes of the largest index built
	size_t live;      // index bytes held now; 0 between calls
} dm2_stats;

// the WR candidate with the smallest frame for a page; 0, or DM_ENOTSUP when no base applies
int dm2_pick_wr(const uint8_t* page, const dm2_ctx* c, dm2_cand* out);
// the DM ops for a page: builds an anchor index over the parent and module spaces, matches the
// page against it, frees the index, and picks the cheapest residual reference. 0, or DM_ENOTSUP
// when no op pays or the index was skipped (counted in dm2_stats.skipped)
int dm2_pick_dm(const uint8_t* page, const dm2_ctx* c, dm2_plan* out);
const dm2_stats* dm2_stats_get(void);
void dm2_stats_reset(void);
// the anchor index takes its scratch here; the defaults are malloc and free
void* dm2_alloc(size_t n);
void dm2_free(void* p);
// exact frame size for a candidate, without emitting it; DM_EINVAL when the candidate does not
// apply to the page or context
int dm2_cost(const dm2_cand* k, const uint8_t* page, const dm2_ctx* c);
// writes the frame to out (at most cap bytes) after a self-check; returns its length or a
// negative DM_E code
int dm2_encode(const dm2_cand* k, const uint8_t* page, const dm2_ctx* c, uint8_t* out, size_t cap);
// decodes one v2 frame of n bytes into page; 0 or DM_EINVAL for any malformed or unusable frame
int dm2_decode(const uint8_t* enc, size_t n, const dm2_ctx* c, uint8_t* page);

#endif
