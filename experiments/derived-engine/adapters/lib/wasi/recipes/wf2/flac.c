// libFLAC target: stream decoder over the input bytes (no file IO); emits the final decoder state,
// the sample count, the stream format of the first frame and a 64-bit fnv-1a of the decoded samples
// as little-endian int32
#include "fnv.h"
#include <FLAC/stream_decoder.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MAX_SAMPLES (1u << 21)

typedef struct {
	const uint8_t* d;
	size_t n, pos;
	uint64_t h;
	uint32_t samples;
	unsigned channels, bps, rate;
	int have_format;
} ctx_t;

static FLAC__StreamDecoderReadStatus read_cb(
	const FLAC__StreamDecoder* dec, FLAC__byte buf[], size_t* bytes, void* c
) {
	ctx_t* x = c;
	(void) dec;
	if (x->pos >= x->n) {
		*bytes = 0;
		return FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
	}
	size_t k = x->n - x->pos;
	if (k > *bytes) k = *bytes;
	memcpy(buf, x->d + x->pos, k);
	x->pos += k;
	*bytes = k;
	return FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
}

static FLAC__StreamDecoderSeekStatus seek_cb(
	const FLAC__StreamDecoder* dec, FLAC__uint64 off, void* c
) {
	ctx_t* x = c;
	(void) dec;
	if (off > x->n) return FLAC__STREAM_DECODER_SEEK_STATUS_ERROR;
	x->pos = (size_t) off;
	return FLAC__STREAM_DECODER_SEEK_STATUS_OK;
}

static FLAC__StreamDecoderTellStatus tell_cb(
	const FLAC__StreamDecoder* dec, FLAC__uint64* off, void* c
) {
	ctx_t* x = c;
	(void) dec;
	*off = x->pos;
	return FLAC__STREAM_DECODER_TELL_STATUS_OK;
}

static FLAC__StreamDecoderLengthStatus length_cb(
	const FLAC__StreamDecoder* dec, FLAC__uint64* len, void* c
) {
	ctx_t* x = c;
	(void) dec;
	*len = x->n;
	return FLAC__STREAM_DECODER_LENGTH_STATUS_OK;
}

static FLAC__bool eof_cb(const FLAC__StreamDecoder* dec, void* c) {
	ctx_t* x = c;
	(void) dec;
	return x->pos >= x->n;
}

static FLAC__StreamDecoderWriteStatus write_cb(
	const FLAC__StreamDecoder* dec, const FLAC__Frame* f, const FLAC__int32* const buf[], void* c
) {
	ctx_t* x = c;
	(void) dec;
	if (!x->have_format) {
		x->channels = f->header.channels;
		x->bps = f->header.bits_per_sample;
		x->rate = f->header.sample_rate;
		x->have_format = 1;
	}
	unsigned ch = f->header.channels;
	unsigned bl = f->header.blocksize;
	for (unsigned i = 0; i < bl; i++)
		for (unsigned k = 0; k < ch; k++) {
			FLAC__int32 v = buf[k][i];
			unsigned char b[4] = {
				(unsigned char) v, (unsigned char) (v >> 8), (unsigned char) (v >> 16),
				(unsigned char) (v >> 24)
			};
			uint64_t h = x->h;
			for (int j = 0; j < 4; j++) {
				h ^= b[j];
				h *= 1099511628211ull;
			}
			x->h = h;
		}
	x->samples += bl;
	if (x->samples > MAX_SAMPLES) return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
	return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

static void error_cb(const FLAC__StreamDecoder* dec, FLAC__StreamDecoderErrorStatus s, void* c) {
	(void) dec;
	(void) s;
	(void) c;
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
	ctx_t x;
	memset(&x, 0, sizeof x);
	x.d = data;
	x.n = size;
	x.h = 1469598103934665603ull;
	FLAC__StreamDecoder* dec = FLAC__stream_decoder_new();
	if (!dec) return 0;
	FLAC__stream_decoder_set_md5_checking(dec, 1);
	FLAC__StreamDecoderInitStatus is = FLAC__stream_decoder_init_stream(
		dec, read_cb, seek_cb, tell_cb, length_cb, eof_cb, write_cb, NULL, error_cb, &x
	);
	if (is != FLAC__STREAM_DECODER_INIT_STATUS_OK) {
		folio_emit_u32(0xfffffffeu);
		FLAC__stream_decoder_delete(dec);
		return 0;
	}
	FLAC__bool ok = FLAC__stream_decoder_process_until_end_of_stream(dec);
	FLAC__StreamDecoderState st = FLAC__stream_decoder_get_state(dec);
	folio_emit_u32((unsigned) ok);
	folio_emit_u32((unsigned) st);
	folio_emit_u32(x.samples);
	folio_emit_u32(x.channels);
	folio_emit_u32(x.bps);
	folio_emit_u32(x.rate);
	folio_emit(&x.h, 8);
	FLAC__stream_decoder_finish(dec);
	FLAC__stream_decoder_delete(dec);
	return 0;
}
