// cmark-gfm target: parse the input as markdown and emit the html, xml, commonmark, latex and man
// renders
#include "cmark-gfm.h"
#include "emit.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
	if (size < 8) return 0;
	int options, width;
	memcpy(&options, data, 4);
	memcpy(&width, data + 4, 4);
	options &= CMARK_OPT_SOURCEPOS | CMARK_OPT_HARDBREAKS | CMARK_OPT_UNSAFE | CMARK_OPT_NOBREAKS |
			   CMARK_OPT_NORMALIZE | CMARK_OPT_VALIDATE_UTF8 | CMARK_OPT_SMART;
	if (width < 0 || width > 200) width = 0;

	cmark_node* doc = cmark_parse_document((const char*) (data + 8), size - 8, options);
	char* renders[5] = {
		cmark_render_html(doc, options, NULL),        cmark_render_xml(doc, options),
		cmark_render_commonmark(doc, options, width), cmark_render_latex(doc, options, width),
		cmark_render_man(doc, options, width),
	};
	for (int i = 0; i < 5; i++) {
		size_t n = strlen(renders[i]);
		folio_emit_u32((unsigned) n);
		folio_emit(renders[i], n);
		free(renders[i]);
	}
	cmark_node_free(doc);
	return 0;
}
