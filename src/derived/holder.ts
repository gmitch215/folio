import type { SyncHolder } from '../memory/elastic.ts';
import {
	type EncodeObjective,
	type EncodeOptions,
	isZeroPage,
	type PageContext,
	type PageDecoder
} from './codec.ts';
import { blockBytes, blockKind, decodeDerived, encodeDerived } from './image.ts';
import { modulePageAt } from './module-image.ts';

/** What a holder needs from a codec: whole pages in, frames out. `PageCodec` satisfies it. */
export interface HolderCodec {
	/** Bytes in one page. */
	readonly pageBytes: number;
	/** Codes one page as a frame. */
	encode(page: Uint8Array, context?: PageContext, options?: EncodeOptions): Uint8Array;
	/** Writes the page a frame holds into `into`. */
	decode(frame: Uint8Array, into: Uint8Array, context?: PageContext): void;
	/** Whole 64 KiB compression; a codec with both block methods can hold chunks as blocks. */
	encodeBlock?(page: Uint8Array, level: number): Uint8Array;
	/** Writes the 64 KiB a zstd frame holds into `into`. */
	decodeBlock?(frame: Uint8Array, into: Uint8Array): void;
}

/**
 * How a holder stores a chunk of 64 KiB or more. `zstd` keeps each 64 KiB as one zstd frame, the
 * cheapest to write. `derived` takes the smaller of per-page frames and the zstd frame, at more CPU.
 * `pages` keeps the per-page layout. A chunk under 64 KiB always uses `pages`.
 */
export type HolderMode = 'zstd' | 'derived' | 'pages';

/** Counters of a derived holder. */
export interface DerivedHolderStats {
	/** Chunks held, zero chunks included. */
	chunks: number;
	/** Chunks that are all zero. */
	zeroChunks: number;
	/** Zero pages in the chunks held, zero chunks included. */
	zeroPages: number;
	/** Bytes of the encoded chunks, length prefixes included. */
	storedBytes: number;
	/** Pages the codec encoded. */
	encodedPages: number;
	/** Pages the codec decoded. */
	decodedPages: number;
	/** Milliseconds spent encoding. */
	encodeMs: number;
	/** Milliseconds spent decoding. */
	decodeMs: number;
}

export interface DerivedHolder extends SyncHolder {
	/** The counters since the holder was made. */
	stats(): DerivedHolderStats;
}

/** Options of `derivedHolder`. */
export interface DerivedHolderOptions {
	/** Clock for the codec time counters, default `performance.now`. */
	now?: () => number;
	/** The instantiate image of linear memory; chunk `i` page `p` is predicted by image page `i * pagesPerChunk + p`. */
	module?: Uint8Array;
	/** Storage form of chunks of 64 KiB and more, default `zstd` when the codec has the block methods, else `pages`. */
	mode?: HolderMode;
	/** zstd level of the `zstd` and `derived` modes, 1 to 12, default 1. */
	zstdLevel?: number;
	/** Which members the page frames of the `derived` and `pages` modes may use, default `fast`. */
	objective?: EncodeObjective;
}

interface Entry {
	block: boolean;
	version: number;
	// null for a chunk that is all zero
	bytes: Uint8Array | null;
	zeroPages: number;
}

const maxFrame = 0xffff;
const pagesPerBlock = blockBytes / 4096;

/**
 * A `SyncHolder` that keeps chunks in memory in encoded form, for an `ElasticRegion` whose frames
 * hold the touched chunks and whose cold chunks stay derived. A chunk of 64 KiB or more is held as
 * blocks, each a little-endian u32 length and the block (see `mode`); a smaller chunk is held per
 * page, each a little-endian u16 length (0 for a zero page) and the codec's frame. A chunk that is
 * all zero takes no bytes. Pages are coded alone, against the module image when one is given.
 */
export function derivedHolder(
	codec: HolderCodec,
	options: DerivedHolderOptions = {}
): DerivedHolder {
	const { pageBytes } = codec;
	if (!Number.isInteger(pageBytes) || pageBytes < 4 || pageBytes % 4 !== 0)
		throw new RangeError('pageBytes must be a positive multiple of 4');
	const now = options.now ?? (() => performance.now());
	const module = options.module;
	const blockCodec =
		typeof codec.encodeBlock === 'function' && typeof codec.decodeBlock === 'function';
	const mode: HolderMode = options.mode ?? (blockCodec ? 'zstd' : 'pages');
	if (mode !== 'pages' && !blockCodec)
		throw new TypeError(`mode ${mode} needs a codec with encodeBlock and decodeBlock`);
	const level = options.zstdLevel ?? 1;
	const objective = options.objective ?? 'fast';
	const asBlocks = (bytes: Uint8Array): boolean =>
		mode !== 'pages' &&
		pageBytes === 4096 &&
		bytes.length >= blockBytes &&
		bytes.length % blockBytes === 0;
	const chunks = new Map<number, Entry>();
	const counts: DerivedHolderStats = {
		chunks: 0,
		zeroChunks: 0,
		zeroPages: 0,
		storedBytes: 0,
		encodedPages: 0,
		decodedPages: 0,
		encodeMs: 0,
		decodeMs: 0
	};

	const pagesOf = (bytes: Uint8Array, index: number): number => {
		if (bytes.length % pageBytes !== 0)
			throw new RangeError(
				`chunk ${index} has ${bytes.length} bytes, not a whole number of ${pageBytes}-byte pages`
			);
		return bytes.length / pageBytes;
	};

	const forget = (entry: Entry | undefined): void => {
		if (!entry) return;
		counts.chunks--;
		counts.zeroPages -= entry.zeroPages;
		if (entry.bytes === null) counts.zeroChunks--;
		else counts.storedBytes -= entry.bytes.length;
	};

	const context = (chunk: number, page: number, pages: number): PageContext => ({
		index: chunk * pages + page,
		module: pageBytes === 4096 ? modulePageAt(module, chunk * pages + page) : undefined
	});

	const encodeBlockOf = (sub: Uint8Array, at: number): Uint8Array => {
		if (mode === 'derived')
			return encodeDerived(codec as never, sub, {
				index: at,
				module,
				zstdLevel: level,
				objective
			});
		if (isZeroPage(sub)) return Uint8Array.of(2);
		const z = codec.encodeBlock!(sub, level);
		if (z.length + 1 >= blockBytes + 1) {
			const raw = new Uint8Array(blockBytes + 1);
			raw[0] = 3;
			raw.set(sub, 1);
			return raw;
		}
		const out = new Uint8Array(z.length + 1);
		out[0] = 4;
		out.set(z, 1);
		return out;
	};

	const writeBlocks = (index: number, version: number, bytes: Uint8Array): void => {
		const n = bytes.length / blockBytes;
		const parts: Uint8Array[] = [];
		let total = 0;
		let zeros = 0;
		const t0 = now();
		for (let b = 0; b < n; b++) {
			const sub = bytes.subarray(b * blockBytes, (b + 1) * blockBytes);
			const block = encodeBlockOf(sub, index * n + b);
			if (blockKind(block) === 'zero') zeros++;
			parts.push(block);
			total += 4 + block.length;
			counts.encodedPages += pagesPerBlock;
		}
		counts.encodeMs += now() - t0;
		forget(chunks.get(index));
		counts.chunks++;
		counts.zeroPages += zeros * pagesPerBlock;
		if (zeros === n) {
			chunks.set(index, {
				block: true,
				version,
				bytes: null,
				zeroPages: zeros * pagesPerBlock
			});
			counts.zeroChunks++;
			return;
		}
		const out = new Uint8Array(total);
		const view = new DataView(out.buffer);
		let at = 0;
		for (const part of parts) {
			view.setUint32(at, part.length, true);
			out.set(part, at + 4);
			at += 4 + part.length;
		}
		chunks.set(index, { block: true, version, bytes: out, zeroPages: zeros * pagesPerBlock });
		counts.storedBytes += total;
	};

	const readBlocks = (index: number, entry: Entry, into: Uint8Array): void => {
		const bytes = entry.bytes!;
		const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
		const n = into.length / blockBytes;
		const t0 = now();
		let at = 0;
		for (let b = 0; b < n; b++) {
			const length = view.getUint32(at, true);
			const block = bytes.subarray(at + 4, at + 4 + length);
			decodeDerived(
				codec as unknown as PageDecoder,
				block,
				{ index: index * n + b, module },
				into.subarray(b * blockBytes, (b + 1) * blockBytes)
			);
			counts.decodedPages += pagesPerBlock;
			at += 4 + length;
		}
		counts.decodeMs += now() - t0;
	};

	return {
		read(index, into) {
			const entry = chunks.get(index);
			if (!entry) return undefined;
			if (entry.bytes === null) {
				into.fill(0);
				return entry.version;
			}
			if (entry.block) {
				readBlocks(index, entry, into);
				return entry.version;
			}
			const n = pagesOf(into, index);
			const bytes = entry.bytes;
			const t0 = now();
			let at = 0;
			for (let p = 0; p < n; p++) {
				const len = bytes[at]! | (bytes[at + 1]! << 8);
				at += 2;
				const page = into.subarray(p * pageBytes, (p + 1) * pageBytes);
				if (len === 0) page.fill(0);
				else {
					codec.decode(bytes.subarray(at, at + len), page, context(index, p, n));
					counts.decodedPages++;
				}
				at += len;
			}
			counts.decodeMs += now() - t0;
			return entry.version;
		},
		write(index, version, bytes) {
			const n = pagesOf(bytes, index);
			if (asBlocks(bytes)) {
				writeBlocks(index, version, bytes);
				return;
			}
			const t0 = now();
			const parts: (Uint8Array | null)[] = [];
			let total = 0;
			let zeros = 0;
			for (let p = 0; p < n; p++) {
				const page = bytes.subarray(p * pageBytes, (p + 1) * pageBytes);
				if (isZeroPage(page)) {
					parts.push(null);
					zeros++;
					total += 2;
					continue;
				}
				const encoded = codec.encode(page, context(index, p, n), { objective });
				if (encoded.length < 1 || encoded.length > maxFrame)
					throw new RangeError(
						`codec returned ${encoded.length} bytes for a page; 1 to ${maxFrame} fit`
					);
				parts.push(encoded);
				counts.encodedPages++;
				total += 2 + encoded.length;
			}
			counts.encodeMs += now() - t0;
			forget(chunks.get(index));
			counts.chunks++;
			counts.zeroPages += zeros;
			if (zeros === n) {
				chunks.set(index, { block: false, version, bytes: null, zeroPages: zeros });
				counts.zeroChunks++;
				return;
			}
			const out = new Uint8Array(total);
			let at = 0;
			for (const part of parts) {
				const len = part ? part.length : 0;
				out[at] = len & 0xff;
				out[at + 1] = len >>> 8;
				at += 2;
				if (part) out.set(part, at);
				at += len;
			}
			chunks.set(index, { block: false, version, bytes: out, zeroPages: zeros });
			counts.storedBytes += total;
		},
		stats() {
			return { ...counts };
		}
	};
}
