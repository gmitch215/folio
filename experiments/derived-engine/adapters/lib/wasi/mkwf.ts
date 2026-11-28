// writes the WasmFuzz adapter directories and their goldens on paisley-park:
//   node mkwf.ts <adapters-root> <build-out> <corpus-root> [ids] [est_s est_mb ...]
// the golden is sha256 of the native driver's stdout over the sorted corpus, the same stream the wasm harness writes
import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import {
	chmodSync,
	copyFileSync,
	mkdirSync,
	readFileSync,
	readdirSync,
	writeFileSync
} from 'node:fs';
import { join } from 'node:path';

const [ADAPTERS, BUILD, CORPUS] = process.argv.slice(2, 5);
const SIZES = ['s', 'm'] as const;

interface Target {
	id: string;
	recipe: string;
	family: string;
	domain: string;
	expected_q: number;
	notes: string;
}

const TARGETS: Target[] = [
	{
		id: 'wasmfuzz-cmark-gfm',
		recipe: 'wasmfuzz-cmark',
		family: 'cmark-gfm',
		domain: 'markdown',
		expected_q: 2,
		notes: 'cmark-gfm (github/cmark-gfm 7fe8904e, CommonMark core, no extensions) through a libFuzzer-style target: each input is an 8-byte config (options, width) then markdown; the target renders html, xml, commonmark, latex and man, and emits every render (u32 length, bytes). Corpus: the CommonMark spec examples from test/spec.txt as they appear in that file, with mutated copies in m. Target shape follows cmark-fuzz.c in wasmfuzz harness-suite (9156a74c), which the upstream build comments call unmaintained.'
	},
	{
		id: 'wasmfuzz-pcre2',
		recipe: 'wasmfuzz-pcre2',
		family: 'PCRE2',
		domain: 'text-processing',
		expected_q: 2,
		notes: 'PCRE2 (PCRE2Project/pcre2 0705b4a3, 8-bit, Unicode support, no JIT) through a libFuzzer-style target: byte 0 selects options, byte 1 the pattern length, then pattern and subject; the target emits the compile error or up to 16 matches (rc and ovector pairs). Corpus: the first inputs cycle through a hand-written pattern list three times, the rest use random pattern bytes; flags and subjects are random. The target shape is ours; the upstream pcre2 fuzz support (pcre2fuzzcheck, a differential checker) is not used.'
	},
	{
		id: 'wasmfuzz-stb-image',
		recipe: 'wasmfuzz-stb',
		family: 'stb_image',
		domain: 'graphics',
		expected_q: 4,
		notes: 'stb_image (nothings/stb 6b5799ba), default 8-bit load with the file channel count; the target emits width, height, channels and a 64-bit fnv-1a of the pixels, or the stbi failure reason. Corpus: generated PNG (all colour types with all five filters, paletted), BMP 24-bit, TGA raw and RLE, PPM P6 and P3 images, plus byte-mutated copies (header bytes kept). JPEG and float paths are not in the corpus. Based on tests/local_fuzz/image.c from the same stb commit, without its allocation and IO fault injection.'
	},
	{
		id: 'wasmfuzz-webp',
		recipe: 'wasmfuzz-webp',
		family: 'libwebp',
		domain: 'images',
		expected_q: 4,
		notes: 'libwebp (webmproject/libwebp fd7bb21c, the WasmFuzz pin) through a libFuzzer-style target: WebPDecodeRGBA on the input; the target emits width, height and a 64-bit fnv-1a of the RGBA pixels, or 0xfffffffe when the decoder rejects the input. Corpus: cwebp (native build of the same source) encodes generated images, lossless and lossy with random methods, then byte-mutated copies (header kept). Not the upstream dwebp fuzzer, which does not emit the pixels.'
	},
	{
		id: 'wasmfuzz-jpeg',
		recipe: 'wasmfuzz-jpeg',
		family: 'libjpeg-turbo',
		domain: 'images',
		expected_q: 4,
		notes: 'libjpeg-turbo (libjpeg-turbo/libjpeg-turbo 16317632, the WasmFuzz pin, SIMD off) through a libFuzzer-style target: TurboJPEG header read, then RGB decode; the target emits the decode status, width, height, chroma subsampling, colourspace and a 64-bit fnv-1a of the pixels. Corpus: cjpeg (native build of the same source) encodes generated images at random quality, sampling, progressive and grayscale settings; plus byte-mutated copies. Images above 4 Mpx are skipped in both builds.'
	},
	{
		id: 'wasmfuzz-flac',
		recipe: 'wasmfuzz-flac',
		family: 'FLAC',
		domain: 'audio',
		expected_q: 4,
		notes: 'libFLAC (xiph/flac 59fa3402, the WasmFuzz pin, no Ogg) through a libFuzzer-style target: a stream decoder over the input bytes with read, seek, tell, length and eof callbacks (no file IO), MD5 checking on; the target emits the process result, decoder state, sample count, channels, bits per sample, sample rate and a 64-bit fnv-1a of the decoded samples as int32 little-endian. Corpus: the flac CLI (native build of the same source) encodes generated PCM at 8 to 96 kHz, 1 to 6 channels, 8, 16 and 24 bits, random levels; plus byte-mutated copies. Decoding stops after 2^21 samples.'
	},
	{
		id: 'wasmfuzz-snappy',
		recipe: 'wasmfuzz-snappy',
		family: 'snappy',
		domain: 'compression',
		expected_q: 4,
		notes: 'snappy (google/snappy 94660645, the WasmFuzz pin) through a libFuzzer-style target: each input is compressed and the compressed bytes are round-tripped; then the raw input is decoded as a snappy stream when its claimed length is at most 16 MiB. The target emits the compressed length and fnv-1a, the round-trip flag, and the decode flag, length and fnv-1a. Corpus: generated random, text-like and repetitive buffers from 1 byte to 128 KiB, plus byte-mutated copies. The native oracle is built on paisley-park with the host g++ because the image has no C++ compiler.'
	},
	{
		id: 'wasmfuzz-xml',
		recipe: 'wasmfuzz-xml',
		family: 'libxml2',
		domain: 'xml',
		expected_q: 4,
		notes: 'libxml2 (GNOME/libxml2 v2.15.4, threads, zlib, lzma, iconv and ICU off) through a libFuzzer-style target: xmlReadMemory with no network, then xmlDocDumpFormatMemory; the target emits the parse flag, the output length and a 64-bit fnv-1a of the formatted document, or 0xfffffffe when the parse fails. Corpus: the .xml files of the libxml2 test directory at the same commit (sorted by path), padded with generated documents that use namespaces, entities, CDATA, comments and nested elements; byte-mutated copies are not used.'
	}
];

const sha256 = (data: Buffer) => createHash('sha256').update(data).digest('hex');
const pyCounts = (c: Record<string, number>) => `{'s': ${c.s}, 'm': ${c.m}}`;

function nativeGolden(t: Target, size: string): string {
	const d = join(CORPUS, t.id, size);
	const names = readdirSync(d).sort();
	const r = spawnSync(join(BUILD, t.recipe, 'fuzz.native'), names, {
		cwd: d,
		encoding: 'buffer'
	});
	if (r.status !== 0) {
		throw new Error(`native ${t.id} ${size} rc=${r.status} ${String(r.stderr).slice(-300)}`);
	}
	return sha256(r.stdout);
}

function make(t: Target, est: Record<string, [number, number]>) {
	const i = t.id;
	const d = join(ADAPTERS, i);
	mkdirSync(join(d, 'golden'), { recursive: true });
	copyFileSync(join(BUILD, t.recipe, 'fuzz.wasm'), join(d, 'module.wasm'));
	const msha = sha256(readFileSync(join(d, 'module.wasm')));
	const sizes: Record<string, { corpus: string }> = {};
	const counts: Record<string, number> = {};
	for (const s of SIZES) {
		const g = nativeGolden(t, s);
		writeFileSync(join(d, 'golden', s + '.sha256'), g + '\n');
		sizes[s] = { corpus: `/d/${i}/${s}` };
		counts[s] = readdirSync(join(CORPUS, i, s)).length;
	}
	const check =
		'sha256 of the emitted stream (each call output in corpus order) equals the golden from the native driver of the same target';
	const cfg = {
		id: i,
		family: t.family,
		domain: t.domain,
		provenance: 'source-built',
		module: '{dir}/module.wasm',
		module_sha256: msha,
		ship_module: true,
		check,
		golden: 'golden/{size}.sha256',
		fuzz: { export: 'LLVMFuzzerTestOneInput', alloc: 'malloc', free: 'free', every: 30 },
		sizes
	};
	writeFileSync(join(d, 'config.json'), JSON.stringify(cfg, null, '\t'));
	writeFileSync(
		join(d, 'run'),
		`#!/bin/sh\nexec node /a/lib/wasi/harness.ts /a/${i}/config.json "$@"\n`
	);
	chmodSync(join(d, 'run'), 0o755);
	const maxCount = Math.max(counts.s, counts.m);
	const boundaries = ['init'];
	for (let k = 30; k < maxCount; k += 30) boundaries.push('i' + k);
	boundaries.push('done');
	const adapter = {
		id: i,
		family: t.family,
		domain: t.domain,
		provenance: 'source-built',
		host: 'node',
		source: 'wasmfuzz',
		module: { sha256: msha, path: 'module.wasm' },
		sizes: Object.fromEntries(SIZES.map((s) => [s, { est_s: est[s][0], est_mb: est[s][1] }])),
		boundaries,
		check,
		expected_q: t.expected_q,
		profile: false,
		notes:
			t.notes +
			` Inputs per size: ${pyCounts(counts)}. Boundaries: init, one every 30 inputs, done.`
	};
	writeFileSync(join(d, 'adapter.json'), JSON.stringify(adapter, null, '\t'));
	console.log('made', i, pyCounts(counts), 'module sha', msha.slice(0, 12));
}

function main() {
	// optional argv[5]: comma list of target ids to make (default all); then est_s est_mb per size, in target order
	const only = process.argv[5] ? process.argv[5].split(',') : null;
	const targets = TARGETS.filter((t) => !only || only.includes(t.id));
	const vals = process.argv.slice(6);
	targets.forEach((t, k) => {
		const e: Record<string, [number, number]> = {};
		SIZES.forEach((s, j) => {
			const x = vals.slice((k * 2 + j) * 2, (k * 2 + j) * 2 + 2);
			e[s] = x.length === 2 ? [Number(x[0]), Number(x[1])] : [10, 200];
		});
		make(t, e);
	});
}

main();
