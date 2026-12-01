import {
	codecPageBytes,
	DerivedError,
	type EncodeObjective,
	isZeroPage,
	type PageCodec,
	type PageDecoder
} from './codec.ts';
import { modulePageAt } from './module-image.ts';

/** Codec pages in one 64 KiB Wasm page. */
export const blockPages = 16;
/** Bytes in one Wasm page, the unit a block holds. */
export const blockBytes = 65536;

const headerBytes = 1 + blockPages * 2;

/** How a block is stored. */
export type BlockKind = 'key' | 'delta' | 'zero' | 'raw' | 'zstd' | 'xor';

const kinds: BlockKind[] = ['key', 'delta', 'zero', 'raw', 'zstd', 'xor'];

/**
 * What a block may be coded against. `index` is the Wasm page's position, `parent` the same page in
 * an earlier version (64 KiB), `module` the instantiate image of linear memory (any length; bytes
 * past its end count as unknown).
 */
export interface BlockContext {
	/** The Wasm page's position. */
	index?: number;
	/** The same 64 KiB page in an earlier version. */
	parent?: Uint8Array;
	/** The instantiate image of linear memory, any length. */
	module?: Uint8Array;
	/**
	 * zstd level for a whole-block candidate, 1 to 12, tried when the best block is over one sixteenth
	 * of a page; default 6. 0 turns the candidate off. Higher levels compress more and cost more CPU.
	 */
	zstdLevel?: number;
	/** Which codec members each page frame may use, default `fast`. See `EncodeObjective`. */
	objective?: EncodeObjective;
}

/** The kind a block's first byte names. */
export function blockKind(block: Uint8Array): BlockKind | undefined {
	return block.length > 0 ? kinds[block[0]!] : undefined;
}

function same(a: Uint8Array, b: Uint8Array): boolean {
	for (let i = 0; i < a.length; i++) if (a[i] !== b[i]) return false;
	return true;
}

function check(page: Uint8Array, name: string): void {
	if (page.length !== blockBytes)
		throw new DerivedError('size', `${name} must be ${blockBytes} bytes, got ${page.length}`);
}

function assemble(kind: 0 | 1, lengths: number[], frames: Uint8Array[]): Uint8Array {
	let total = headerBytes;
	for (const f of frames) total += f.length;
	const out = new Uint8Array(total);
	out[0] = kind;
	for (let s = 0; s < blockPages; s++) {
		out[1 + s * 2] = lengths[s]! & 0xff;
		out[2 + s * 2] = lengths[s]! >>> 8;
	}
	let at = headerBytes;
	for (const f of frames) {
		out.set(f, at);
		at += f.length;
	}
	return out;
}

function encodeKey(
	codec: PageCodec,
	page: Uint8Array,
	index: number,
	module: Uint8Array | undefined,
	objective: EncodeObjective
): Uint8Array {
	const lengths: number[] = [];
	const frames: Uint8Array[] = [];
	for (let s = 0; s < blockPages; s++) {
		const sub = page.subarray(s * codecPageBytes, (s + 1) * codecPageBytes);
		if (isZeroPage(sub)) {
			lengths.push(0);
			continue;
		}
		const frame = codec.encode(
			sub,
			{
				index: index * blockPages + s,
				module: modulePageAt(module, index * blockPages + s)
			},
			{ objective }
		);
		lengths.push(frame.length);
		frames.push(frame);
	}
	return assemble(0, lengths, frames);
}

function encodeDelta(
	codec: PageCodec,
	page: Uint8Array,
	parent: Uint8Array,
	index: number,
	module: Uint8Array | undefined,
	objective: EncodeObjective
): Uint8Array {
	const lengths: number[] = [];
	const frames: Uint8Array[] = [];
	for (let s = 0; s < blockPages; s++) {
		const sub = page.subarray(s * codecPageBytes, (s + 1) * codecPageBytes);
		const par = parent.subarray(s * codecPageBytes, (s + 1) * codecPageBytes);
		if (same(sub, par)) {
			lengths.push(0);
			continue;
		}
		const frame = codec.encode(
			sub,
			{
				index: index * blockPages + s,
				parent: par,
				module: modulePageAt(module, index * blockPages + s)
			},
			{ objective }
		);
		lengths.push(frame.length);
		frames.push(frame);
	}
	return assemble(1, lengths, frames);
}

/**
 * Encodes one 64 KiB page as the smallest of: a zero block, a delta against `parent`, a key block
 * coded alone (against the module image when given), the whole 64 KiB compressed with zstd, the
 * bytes XORed with the parent and compressed with zstd, and the raw bytes. The whole-block form sees repeats across the sixteen codec pages that the per-page
 * frames cannot. A delta stores a zero length for each of the sixteen codec pages that did not change.
 */
export function encodeDerived(
	codec: PageCodec,
	page: Uint8Array,
	context: BlockContext = {}
): Uint8Array {
	check(page, 'page');
	if (context.parent) check(context.parent, 'parent');
	if (isZeroPage(page)) return Uint8Array.of(2);
	const index = context.index ?? 0;
	let best: Uint8Array | undefined;
	const objective = context.objective ?? 'fast';
	if (context.parent)
		best = encodeDelta(codec, page, context.parent, index, context.module, objective);
	if (!best || best.length > blockBytes / 16) {
		const key = encodeKey(codec, page, index, context.module, objective);
		if (!best || key.length < best.length) best = key;
	}
	const level = context.zstdLevel ?? 6;
	if (level > 0 && best.length > blockBytes / 16) {
		const z = codec.encodeBlock(page, level);
		if (z.length + 1 < best.length) {
			best = new Uint8Array(z.length + 1);
			best[0] = 4;
			best.set(z, 1);
		}
		if (context.parent) {
			const x = new Uint8Array(blockBytes);
			for (let i = 0; i < blockBytes; i++) x[i] = page[i]! ^ context.parent[i]!;
			const zx = codec.encodeBlock(x, level);
			if (zx.length + 1 < best.length) {
				best = new Uint8Array(zx.length + 1);
				best[0] = 5;
				best.set(zx, 1);
			}
		}
	}
	if (best.length > blockBytes) {
		const raw = new Uint8Array(blockBytes + 1);
		raw[0] = 3;
		raw.set(page, 1);
		return raw;
	}
	return best;
}

/**
 * Decodes a block. A delta block needs `context.parent`, and a block whose frames used the module
 * image needs `context.module`; a missing one throws `DerivedError` with code `context`. With `into`,
 * a 64 KiB buffer, the page is written there and `into` is returned, so a caller that holds a frame
 * decodes with no temporary array and no copy.
 */
export function decodeDerived(
	decoder: PageDecoder,
	block: Uint8Array,
	context: BlockContext = {},
	into?: Uint8Array
): Uint8Array {
	const kind = blockKind(block);
	if (kind === undefined)
		throw new DerivedError('frame', 'block is empty or has an unknown kind');
	if (into) check(into, 'into');
	const target = () => into ?? new Uint8Array(blockBytes);
	if (kind === 'zero') {
		if (block.length !== 1) throw new DerivedError('frame', 'a zero block is one byte');
		return into ? into.fill(0) : new Uint8Array(blockBytes);
	}
	if (kind === 'raw') {
		if (block.length !== blockBytes + 1)
			throw new DerivedError('frame', `a raw block is ${blockBytes + 1} bytes`);
		if (!into) return block.slice(1);
		into.set(block.subarray(1));
		return into;
	}
	if (kind === 'xor') {
		if (!context.parent) throw new DerivedError('context', 'an xor block needs the parent');
		check(context.parent, 'parent');
		const out = target();
		decoder.decodeBlock(block.subarray(1), out);
		for (let i = 0; i < blockBytes; i++) out[i] = out[i]! ^ context.parent[i]!;
		return out;
	}
	if (kind === 'zstd') {
		const out = target();
		decoder.decodeBlock(block.subarray(1), out);
		return out;
	}
	if (block.length < headerBytes)
		throw new DerivedError('frame', 'block is shorter than its header');
	if (kind === 'delta') {
		if (!context.parent) throw new DerivedError('context', 'a delta block needs the parent');
		check(context.parent, 'parent');
	}
	const index = context.index ?? 0;
	const out = target();
	let at = headerBytes;
	for (let s = 0; s < blockPages; s++) {
		const length = block[1 + s * 2]! | (block[2 + s * 2]! << 8);
		const sub = out.subarray(s * codecPageBytes, (s + 1) * codecPageBytes);
		if (length === 0) {
			if (kind === 'delta')
				sub.set(context.parent!.subarray(s * codecPageBytes, (s + 1) * codecPageBytes));
			else if (into) sub.fill(0);
			continue;
		}
		if (at + length > block.length)
			throw new DerivedError('frame', 'block ends inside a frame');
		decoder.decode(block.subarray(at, at + length), sub, {
			index: index * blockPages + s,
			parent:
				kind === 'delta'
					? context.parent!.subarray(s * codecPageBytes, (s + 1) * codecPageBytes)
					: undefined,
			module: modulePageAt(context.module, index * blockPages + s)
		});
		at += length;
	}
	if (at !== block.length) throw new DerivedError('frame', 'block has bytes past its last frame');
	return out;
}
