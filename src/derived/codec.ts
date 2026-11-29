import { codecBase64 } from './codec-module.ts';
import { decoderBase64 } from './decoder-module.ts';

/** Bytes in one codec page. A 64 KiB Wasm page holds sixteen. */
export const codecPageBytes = 4096;

const frameLimit = 4608;
const parentAt = codecPageBytes;
const moduleAt = codecPageBytes * 2;
const encAt = codecPageBytes * 3;
const outAt = encAt + frameLimit;

/** The members a frame can name; the first byte of a frame is the member id. */
export type PageMember = 'zero' | 'const' | 'module' | 'temporal' | 'w32' | 'w64' | 'zstd' | 'raw';

const memberIds: Record<number, PageMember> = {
	0: 'zero',
	1: 'const',
	2: 'module',
	3: 'temporal',
	11: 'w32',
	12: 'w64',
	13: 'zstd',
	14: 'raw'
};

/** What a refused call got wrong: a frame, its context, the codec, a size, a module or an allocator state. */
export type DerivedErrorCode = 'frame' | 'context' | 'codec' | 'size' | 'module' | 'extent';

/** A frame or call the codec refuses. `code` says which part was wrong. */
export class DerivedError extends Error {
	/** Which part was wrong. */
	readonly code: DerivedErrorCode;

	constructor(code: DerivedErrorCode, detail: string) {
		super(`derived codec refused (${code}): ${detail}`);
		this.name = 'DerivedError';
		this.code = code;
	}
}

/**
 * What a page may be coded against. `index` is the page's position, `parent` the same page in an
 * earlier version, `module` the same page of the instantiate image. Each is optional; a frame that
 * used one cannot be decoded without it.
 */
export interface PageContext {
	/** Page position, passed to the codec's page-index context. */
	index?: number;
	/** The same 4 KiB page in an earlier version. */
	parent?: Uint8Array;
	/** The same 4 KiB page of the instantiate image. */
	module?: Uint8Array;
}

/** Memory the codec holds, in bytes. */
export interface CodecStats {
	/** Bytes taken from the persistent pool (the zstd contexts). */
	persistUsed: number;
	/** Peak bytes of per-call scratch. */
	scratchPeak: number;
	/** Size of the module's linear memory. */
	memory: number;
}

/** Decodes frames. */
export interface PageDecoder {
	/** Bytes in one codec page. */
	readonly pageBytes: typeof codecPageBytes;
	/** Writes the page a frame holds into `into`. Throws `DerivedError` on a bad frame. */
	decode(frame: Uint8Array, into: Uint8Array, context?: PageContext): void;
	/** Writes the 64 KiB a zstd frame holds into `into`. Throws `DerivedError` on a bad frame. */
	decodeBlock(frame: Uint8Array, into: Uint8Array): void;
	/** Memory the decoder's module holds. */
	stats(): CodecStats;
}

/** Encodes and decodes frames. The frame is a copy the caller may keep. */
export interface PageCodec extends PageDecoder {
	/** Returns the smallest frame among the catalog's members, 4 to 4,100 bytes. */
	encode(page: Uint8Array, context?: PageContext): Uint8Array;
	/** Compresses a whole 64 KiB page with zstd at `level`, 1 to {@link maxBlockLevel}. */
	encodeBlock(page: Uint8Array, level: number): Uint8Array;
}

/** The highest zstd level the encoder module carries. */
export const maxBlockLevel = 12;

const blockPageBytes = 65536;

/** Names the member a frame used. */
export function frameMember(frame: Uint8Array): PageMember | undefined {
	return frame.length > 0 ? memberIds[frame[0]!] : undefined;
}

interface Exports {
	memory: WebAssembly.Memory;
	derived_io(): number;
	derived_init(): number;
	derived_decode(n: number, index: number, flags: number): number;
	derived_encode?(index: number, flags: number): number;
	derived_block_io(): number;
	derived_block_decode(n: number): number;
	derived_block_encode?(level: number): number;
	derived_persist_used(): number;
	derived_scratch_peak(): number;
}

function bytesOf(text: string): Uint8Array<ArrayBuffer> {
	const raw = atob(text);
	const out = new Uint8Array(raw.length);
	for (let i = 0; i < raw.length; i++) out[i] = raw.charCodeAt(i);
	return out;
}

let decoderModule: WebAssembly.Module | undefined;
let codecModule: WebAssembly.Module | undefined;

/**
 * The compiled decoder. The first call compiles the embedded bytes, so on Workers make it at module
 * scope, where compiling is allowed, and not inside a request.
 */
export function compileDecoder(): WebAssembly.Module {
	decoderModule ??= new WebAssembly.Module(bytesOf(decoderBase64));
	return decoderModule;
}

/** The compiled encoder and decoder. The first call compiles; see `compileDecoder`. */
export function compileCodec(): WebAssembly.Module {
	codecModule ??= new WebAssembly.Module(bytesOf(codecBase64));
	return codecModule;
}

function open(module: WebAssembly.Module): { x: Exports; heap: Uint8Array; io: number } {
	const x = new WebAssembly.Instance(module, {}).exports as unknown as Exports;
	const rc = x.derived_init();
	if (rc !== 0) throw new DerivedError('codec', `init returned ${rc}`);
	return { x, heap: new Uint8Array(x.memory.buffer), io: x.derived_io() };
}

function stage(
	heap: Uint8Array,
	io: number,
	at: number,
	bytes: Uint8Array | undefined,
	name: string
): number {
	if (bytes === undefined) return 0;
	if (bytes.length !== codecPageBytes)
		throw new DerivedError(
			'size',
			`${name} must be ${codecPageBytes} bytes, got ${bytes.length}`
		);
	heap.set(bytes, io + at);
	return 1;
}

function build(module: WebAssembly.Module, encode: boolean): PageCodec {
	const { x, heap, io } = open(module);
	const blockIo = x.derived_block_io();
	if (encode && !x.derived_encode) throw new DerivedError('module', 'module has no encoder');
	const flagsFor = (context: PageContext | undefined): number =>
		stage(heap, io, parentAt, context?.parent, 'parent') |
		(stage(heap, io, moduleAt, context?.module, 'module') << 1);
	return {
		pageBytes: codecPageBytes,
		encode(page, context) {
			if (!x.derived_encode) throw new DerivedError('module', 'this codec only decodes');
			if (page.length !== codecPageBytes)
				throw new DerivedError(
					'size',
					`page must be ${codecPageBytes} bytes, got ${page.length}`
				);
			heap.set(page, io);
			const flags = flagsFor(context);
			const n = x.derived_encode(context?.index ?? 0, flags);
			if (n < 0) throw new DerivedError('codec', `encode returned ${n}`);
			return heap.slice(io + encAt, io + encAt + n);
		},
		encodeBlock(page, level) {
			if (!x.derived_block_encode)
				throw new DerivedError('module', 'this codec only decodes');
			if (page.length !== blockPageBytes)
				throw new DerivedError(
					'size',
					`page must be ${blockPageBytes} bytes, got ${page.length}`
				);
			if (!Number.isInteger(level) || level < 1 || level > maxBlockLevel)
				throw new RangeError(`level must be an integer from 1 to ${maxBlockLevel}`);
			heap.set(page, blockIo);
			const n = x.derived_block_encode(level);
			if (n < 0) throw new DerivedError('codec', `block encode returned ${n}`);
			return heap.slice(blockIo + blockPageBytes, blockIo + blockPageBytes + n);
		},
		decodeBlock(frame, into) {
			if (frame.length < 1 || frame.length > blockPageBytes)
				throw new DerivedError(
					'frame',
					`length ${frame.length} is outside 1 to ${blockPageBytes}`
				);
			if (into.length !== blockPageBytes)
				throw new DerivedError(
					'size',
					`into must be ${blockPageBytes} bytes, got ${into.length}`
				);
			heap.set(frame, blockIo);
			const r = x.derived_block_decode(frame.length);
			if (r !== 0) throw new DerivedError('frame', `block decode returned ${r}`);
			into.set(heap.subarray(blockIo + blockPageBytes, blockIo + 2 * blockPageBytes));
		},
		decode(frame, into, context) {
			if (frame.length < 4 || frame.length > frameLimit)
				throw new DerivedError(
					'frame',
					`length ${frame.length} is outside 4 to ${frameLimit}`
				);
			if (into.length !== codecPageBytes)
				throw new DerivedError(
					'size',
					`into must be ${codecPageBytes} bytes, got ${into.length}`
				);
			const member = memberIds[frame[0]!];
			if (member === undefined) throw new DerivedError('frame', `unknown member ${frame[0]}`);
			if (member === 'module' && !context?.module)
				throw new DerivedError('context', 'the frame needs the module page');
			if (member === 'temporal' && !context?.parent)
				throw new DerivedError('context', 'the frame needs the parent page');
			heap.set(frame, io + encAt);
			const flags = flagsFor(context);
			const r = x.derived_decode(frame.length, context?.index ?? 0, flags);
			if (r !== 0) throw new DerivedError('frame', `decode returned ${r}`);
			into.set(heap.subarray(io + outAt, io + outAt + codecPageBytes));
		},
		stats() {
			return {
				persistUsed: x.derived_persist_used(),
				scratchPeak: x.derived_scratch_peak(),
				memory: x.memory.buffer.byteLength
			};
		}
	};
}

/**
 * A decode-only codec over the embedded decoder (about 70 KB of Wasm), or over `module` when the
 * bundler hands you one. Each call to this function makes a private instance.
 */
export function createPageDecoder(module?: WebAssembly.Module): PageDecoder {
	return build(module ?? compileDecoder(), false);
}

/**
 * An encoding and decoding codec over the embedded module (about 190 KB of Wasm), or over `module`.
 * The catalog is zero, constant, module image, parent page, 32-bit and 64-bit word deltas and zstd
 * level 1, with a raw fallback; the smallest frame wins.
 */
export function createPageCodec(module?: WebAssembly.Module): PageCodec {
	return build(module ?? compileCodec(), true);
}

/** True when every byte of `page` is zero. */
export function isZeroPage(page: Uint8Array): boolean {
	if (page.byteOffset % 4 === 0 && page.length % 4 === 0) {
		const words = new Uint32Array(page.buffer, page.byteOffset, page.length >>> 2);
		for (let i = 0; i < words.length; i++) if (words[i] !== 0) return false;
		return true;
	}
	for (let i = 0; i < page.length; i++) if (page[i] !== 0) return false;
	return true;
}
