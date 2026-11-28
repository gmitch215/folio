// snappy target: compresses the input and checks the round trip, then decodes the raw input as a compressed stream;
// emits the compressed length and fnv-1a, the round-trip flag, and the decode result (flag, length, fnv-1a)
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <string>
#include <snappy.h>
#include "fnv.h"

#define MAX_OUT (1u << 24)

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	std::string comp;
	snappy::Compress(reinterpret_cast<const char *>(data), size, &comp);
	folio_emit_u32((unsigned)comp.size());
	emit_fnv(comp.data(), comp.size());

	std::string back;
	bool rt = snappy::Uncompress(comp.data(), comp.size(), &back) && back.size() == size &&
		(size == 0 || memcmp(back.data(), data, size) == 0);
	folio_emit_u32((unsigned)rt);

	size_t claimed = 0;
	if (!snappy::GetUncompressedLength(reinterpret_cast<const char *>(data), size, &claimed) || claimed > MAX_OUT) {
		folio_emit_u32(0xfffffffeu);
		return 0;
	}
	std::string raw;
	bool ok = snappy::Uncompress(reinterpret_cast<const char *>(data), size, &raw);
	folio_emit_u32((unsigned)ok);
	folio_emit_u32((unsigned)raw.size());
	if (ok) emit_fnv(raw.data(), raw.size());
	return 0;
}
