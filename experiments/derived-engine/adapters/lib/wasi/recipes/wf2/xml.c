// libxml2 target: parses the input as a document (no network, no external entities) and writes it
// back formatted; emits the parse flag, then the output length and a 64-bit fnv-1a of the
// serialized document
#include "fnv.h"
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <stddef.h>
#include <stdint.h>

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
	static int init;
	if (!init) {
		xmlInitParser();
		init = 1;
	}
	if (size > (1u << 22)) return 0;
	xmlDocPtr doc = xmlReadMemory(
		(const char*) data, (int) size, "input.xml", NULL,
		XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING
	);
	if (!doc) {
		folio_emit_u32(0xfffffffeu);
		return 0;
	}
	folio_emit_u32(1);
	xmlChar* out = NULL;
	int olen = 0;
	xmlDocDumpFormatMemory(doc, &out, &olen, 1);
	folio_emit_u32((unsigned) olen);
	if (out) {
		emit_fnv(out, (size_t) olen);
		xmlFree(out);
	}
	xmlFreeDoc(doc);
	return 0;
}
