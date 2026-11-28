// pcre2 target: byte 0 holds option flags, byte 1 the pattern length, then the pattern and the
// subject; emits the compile error or each match (up to 16, restarting after an empty match)
#define PCRE2_CODE_UNIT_WIDTH 8
#include "pcre2.h"
#include "emit.h"
#include <stdint.h>
#include <stdlib.h>

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
	if (size < 3) return 0;
	uint32_t opts = 0;
	if (data[0] & 1) opts |= PCRE2_CASELESS;
	if (data[0] & 2) opts |= PCRE2_MULTILINE;
	if (data[0] & 4) opts |= PCRE2_DOTALL;
	if (data[0] & 8) opts |= PCRE2_EXTENDED;
	if (data[0] & 16) opts |= PCRE2_UNGREEDY;
	size_t plen = data[1];
	if (plen > size - 2) plen = size - 2;
	const uint8_t* subj = data + 2 + plen;
	size_t slen = size - 2 - plen;

	int err = 0;
	PCRE2_SIZE erroff = 0;
	pcre2_code* re = pcre2_compile(data + 2, plen, opts, &err, &erroff, NULL);
	if (!re) {
		folio_emit_u32(0xfffffffeu);
		folio_emit_u32((unsigned) err);
		folio_emit_u32((unsigned) erroff);
		return 0;
	}
	pcre2_match_data* md = pcre2_match_data_create_from_pattern(re, NULL);
	size_t start = 0;
	for (int m = 0; m < 16 && start <= slen; m++) {
		int rc = pcre2_match(re, subj, slen, start, 0, md, NULL);
		folio_emit_u32((unsigned) rc);
		if (rc < 0) break;
		PCRE2_SIZE* ov = pcre2_get_ovector_pointer(md);
		folio_emit_u32((unsigned) ov[0]);
		folio_emit_u32((unsigned) ov[1]);
		start = ov[1] == ov[0] ? ov[1] + 1 : ov[1];
	}
	pcre2_match_data_free(md);
	pcre2_code_free(re);
	return 0;
}
