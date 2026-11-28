#ifndef DM_P4PACK_H
#define DM_P4PACK_H

#include <stddef.h>
#include <stdint.h>

// one artifact (a pack member or the module) at [base, base + len) of the corpus buffer
typedef struct dm_p4_art {
	char *name;
	uint32_t base;
	uint32_t len;
} dm_p4_art;

typedef struct dm_p4_corpus {
	uint8_t *buf;
	size_t cap;
	uint32_t n;
	dm_p4_art *art;
	uint32_t nart, capart;
	uint32_t hbits;
	uint32_t *head; // bucket -> newest window position + 1
	uint32_t *next; // window position -> previous window in its bucket + 1
} dm_p4_corpus;

// one maximal copy: image bytes [pos, pos + len) equal artifact art's bytes [off, off + len)
typedef struct dm_p4_match {
	uint32_t art;
	uint32_t off;
	uint32_t len;
	uint32_t pos;
} dm_p4_match;

typedef struct dm_p4_matches {
	dm_p4_match *m;
	size_t n, cap;
	uint64_t cap_hits; // windows whose candidate chain was cut at the cap
} dm_p4_matches;

int dm_p4_corpus_add(dm_p4_corpus *c, const char *name, const uint8_t *data, size_t len);
int dm_p4_corpus_index(dm_p4_corpus *c);
void dm_p4_corpus_free(dm_p4_corpus *c);
// the pack directory's raw.bin and raw.tsv: one artifact per member, named by its raw.tsv line
int dm_p4_load_pack(dm_p4_corpus *c, const char *dir);
int dm_p4_scan(const dm_p4_corpus *c, const uint8_t *img, size_t n, dm_p4_matches *out);
void dm_p4_matches_free(dm_p4_matches *out);

// bytes of one STRING_REF: LEB128 artifact id, offset and length, plus one transform byte
size_t dm_p4_ref_bytes(uint32_t art, uint32_t off, uint32_t len);

int dm_p4_packstrings_main(int argc, char **argv);

#endif
