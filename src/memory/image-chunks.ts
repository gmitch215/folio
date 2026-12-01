import type { MemoryImage } from './bake.ts';
import { pageBytes } from './pages.ts';

const defaultPagesPerChunk = 32;
const defaultInFlight = 4;
const maxPages = 65536;
const maxContextBytes = 4096;
const hexDigest = /^[0-9a-f]{64}$/;
const chunkName = /^c\d{3,}\.bin$/;

/** One chunk file: the pages it holds in file order, and the hash of each. */
export type ImageChunk = { file: string; pages: number[]; hashes: number[] };

/**
 * The index of a chunked image, as JSON. `version` is 2 when `extent` is set, 1 otherwise.
 * `streams` and `handles` are opaque here; the host validates them when it replays them.
 */
export type ImageIndex = {
	version: 1 | 2;
	pageBytes: number;
	byteLength: number;
	module?: string;
	extent?: { pages: number };
	context: string;
	chunks: ImageChunk[];
	streams: unknown[];
	handles: unknown[];
};

/** What the index must equal. An expectation left out is not checked. */
export type ImageExpectation = { context?: string; module?: string };

/** Why an apply refused: the index, the expectation, the memory, a fetch, a file size or a hash. */
export type ImageChunkCode =
	'index' | 'context' | 'module' | 'memory' | 'fetch' | 'length' | 'hash';

/** Fetches one chunk file by name. The bytes are the whole file. */
export type ChunkFetch = (file: string) => Promise<Uint8Array>;

/** What `chunkImage` takes beyond the image. */
export type ChunkOptions = {
	context: string;
	extent?: { pages: number };
	streams?: unknown[];
	handles?: unknown[];
	pagesPerChunk?: number;
};

/** What `applyImageChunks` does beyond its defaults. */
export type ApplyChunksOptions = { inFlight?: number; expect?: ImageExpectation };

/** What an apply wrote. */
export type ImageChunksApplied = { files: number; pages: number; bytes: number };

/** A refusal. `bytesWritten` says whether the memory already holds bytes from this image. */
export class ImageChunkError extends Error {
	readonly code: ImageChunkCode;
	readonly bytesWritten: number;

	constructor(code: ImageChunkCode, message: string, bytesWritten = 0) {
		super(message);
		this.name = 'ImageChunkError';
		this.code = code;
		this.bytesWritten = bytesWritten;
	}
}

/**
 * A 32-bit hash over the little-endian words of one page. Equal pages hash equal, but unequal
 * pages can collide.
 */
export function pageHash(page: Uint8Array): number {
	// a view cut from a larger buffer can start off a word boundary
	const aligned = page.byteOffset % 4 === 0 ? page : page.slice();
	const words = new Int32Array(aligned.buffer, aligned.byteOffset, aligned.byteLength >> 2);
	let hash = 0;
	for (let i = 0; i < words.length; i++) hash = (Math.imul(hash, 31) + words[i]!) | 0;
	return hash;
}

function contextProblem(context: unknown): string | undefined {
	if (typeof context !== 'string') return 'no context';
	const size = new TextEncoder().encode(context).length;
	if (size === 0 || size > maxContextBytes)
		return `context is ${size} bytes, it must hold 1 to ${maxContextBytes}`;
	return undefined;
}

/**
 * Splits an image into chunk files of `pagesPerChunk` pages (default 32) and the index that names
 * them. The files are views into `image.data`. The image must carry memory only: changed globals
 * and table slots cannot be stored in this format.
 */
export function chunkImage(
	image: MemoryImage,
	options: ChunkOptions
): { index: ImageIndex; files: Record<string, Uint8Array> } {
	const perChunk = options.pagesPerChunk ?? defaultPagesPerChunk;
	if (!Number.isInteger(perChunk) || perChunk < 1)
		throw new RangeError('pagesPerChunk must be a positive integer');
	const problem = contextProblem(options.context);
	if (problem) throw new RangeError(problem);
	if (image.context !== undefined && image.context !== options.context)
		throw new RangeError('image.context differs from options.context');
	if (image.data.length !== image.pages.length * pageBytes)
		throw new RangeError('data is not pages.length pages');
	if (Object.keys(image.globals ?? {}).length || image.tableSlots?.length)
		throw new RangeError(
			'a chunked image holds memory only; globals and table slots are not stored'
		);
	if (options.extent && options.extent.pages * pageBytes !== image.byteLength)
		throw new RangeError('extent is not byteLength in pages');
	const index: ImageIndex = {
		version: options.extent ? 2 : 1,
		pageBytes,
		byteLength: image.byteLength,
		...(image.module === undefined ? {} : { module: image.module }),
		...(options.extent ? { extent: { pages: options.extent.pages } } : {}),
		context: options.context,
		chunks: [],
		streams: options.streams ?? [],
		handles: options.handles ?? []
	};
	const files: Record<string, Uint8Array> = {};
	for (let at = 0; at < image.pages.length; at += perChunk) {
		const pages = image.pages.slice(at, at + perChunk);
		const bytes = image.data.subarray(at * pageBytes, (at + pages.length) * pageBytes);
		const file = `c${String(index.chunks.length).padStart(3, '0')}.bin`;
		files[file] = bytes;
		index.chunks.push({
			file,
			pages,
			hashes: pages.map((_, i) =>
				pageHash(bytes.subarray(i * pageBytes, (i + 1) * pageBytes))
			)
		});
	}
	return { index, files };
}

/** The index as an `ImageIndex`, or the reason it is not one. Every field and bound is checked. */
export function parseImageIndex(value: unknown): ImageIndex | string {
	const v = value as Partial<ImageIndex> | null;
	if (!v || typeof v !== 'object') return 'index is not an object';
	if (v.version !== 1 && v.version !== 2) return `index version ${String(v.version)}`;
	if (v.pageBytes !== pageBytes) return `page size ${String(v.pageBytes)}`;
	if (!Number.isInteger(v.byteLength) || (v.byteLength as number) % pageBytes !== 0)
		return 'byteLength is not a whole number of pages';
	const pages = (v.byteLength as number) / pageBytes;
	if (pages < 1 || pages > maxPages)
		return `byteLength is ${String(v.byteLength)}, outside 1 to ${maxPages} pages`;
	if (v.version === 2 && v.extent === undefined) return 'index version 2 needs an extent';
	if (v.extent !== undefined) {
		if (v.version !== 2) return 'extent needs index version 2';
		const extentPages = (v.extent as { pages?: unknown } | null)?.pages;
		if (extentPages !== pages) return 'extent pages do not equal byteLength';
	}
	const context = contextProblem(v.context);
	if (context) return context;
	if (v.module !== undefined && (typeof v.module !== 'string' || !hexDigest.test(v.module)))
		return 'module is not 64 lowercase hex characters';
	if (!Array.isArray(v.chunks)) return 'no chunk list';
	if (!Array.isArray(v.streams) || !Array.isArray(v.handles)) return 'no stream or handle record';
	const files = new Set<string>();
	const seen = new Set<number>();
	for (const c of v.chunks) {
		if (typeof c?.file !== 'string' || !chunkName.test(c.file) || files.has(c.file))
			return `chunk ${String(c?.file)} is malformed or repeated`;
		files.add(c.file);
		if (!Array.isArray(c.pages) || !Array.isArray(c.hashes) || c.pages.length === 0)
			return `chunk ${c.file} is malformed`;
		if (c.pages.length !== c.hashes.length) return `chunk ${c.file} has no hash for each page`;
		let last = -1;
		for (const p of c.pages) {
			if (!Number.isInteger(p) || p <= last || p >= pages)
				return `chunk ${c.file} page ${String(p)} is out of order or beyond ${pages} pages`;
			// two chunks holding one page could land in either order, so refuse the index
			if (seen.has(p)) return `page ${p} is in two chunks`;
			seen.add(p);
			last = p;
		}
		if (!c.hashes.every((h) => Number.isInteger(h) && h >= -0x80000000 && h <= 0x7fffffff))
			return `chunk ${c.file} has a hash that is not 32 bits`;
	}
	return v as ImageIndex;
}

type Refusal = { code: 'index' | 'context' | 'module'; reason: string };

function refusalFor(index: ImageIndex | undefined, expect: ImageExpectation): Refusal | undefined {
	if (!index) return { code: 'index', reason: 'no image is published' };
	if (expect.context !== undefined && index.context !== expect.context)
		return { code: 'context', reason: 'context differs' };
	if (expect.module !== undefined && index.module !== expect.module)
		return {
			code: 'module',
			reason:
				index.module === undefined ? 'the image carries no module digest' : 'module differs'
		};
	return undefined;
}

/** Whether an image may be applied to a site with these expectations, and the reason when not. */
export function imageVerdict(
	index: ImageIndex | undefined,
	expect: ImageExpectation
): { use: true } | { use: false; reason: string } {
	const refusal = refusalFor(index, expect);
	return refusal ? { use: false, reason: refusal.reason } : { use: true };
}

/**
 * The key an image is compared by: the named parts, sorted by name and joined as `name=value` with
 * `|`. A part whose name or value holds `|` or `=` would make two keys equal, so it is refused.
 */
export function imageContext(parts: Record<string, string>): string {
	const keys = Object.keys(parts).sort();
	if (keys.length === 0) throw new RangeError('imageContext needs at least one part');
	return keys
		.map((key) => {
			const value = parts[key]!;
			if (key === '' || /[|=]/.test(key) || value.includes('|'))
				throw new RangeError(`context part ${key} holds a separator`);
			return `${key}=${value}`;
		})
		.join('|');
}

function chunkProblem(
	chunk: ImageChunk,
	bytes: Uint8Array
): { code: 'length' | 'hash'; reason: string } | undefined {
	const want = chunk.pages.length * pageBytes;
	if (bytes.byteLength !== want)
		return {
			code: 'length',
			reason: `${chunk.file} is ${bytes.byteLength} bytes, expected ${want}`
		};
	for (let i = 0; i < chunk.pages.length; i++) {
		const page = bytes.subarray(i * pageBytes, (i + 1) * pageBytes);
		if (pageHash(page) !== chunk.hashes[i])
			return {
				code: 'hash',
				reason: `${chunk.file} page ${chunk.pages[i]} does not match its hash`
			};
	}
	return undefined;
}

const message = (e: unknown) => (e instanceof Error ? e.message : String(e));

/**
 * Writes an image's pages into `memory`, which a `WebAssembly.Memory` grows to fit and a byte array
 * must already fit. The index and the expectation are checked before the memory is touched. Each
 * file is checked against its page hashes before any of its bytes land, so a refusal on one file
 * leaves the earlier files written. `bytesWritten` on the error says whether that happened, and the
 * caller then drops the memory. At most `inFlight` (default 4) files are fetched at once.
 */
export async function applyImageChunks(
	memory: Uint8Array | WebAssembly.Memory,
	index: ImageIndex,
	fetchChunk: ChunkFetch,
	options: ApplyChunksOptions = {}
): Promise<ImageChunksApplied> {
	const parsed = parseImageIndex(index);
	if (typeof parsed === 'string') throw new ImageChunkError('index', parsed);
	const refusal = refusalFor(parsed, options.expect ?? {});
	if (refusal) throw new ImageChunkError(refusal.code, refusal.reason);
	const width = options.inFlight ?? defaultInFlight;
	if (!Number.isInteger(width) || width < 1)
		throw new RangeError('inFlight must be a positive integer');
	if (memory instanceof WebAssembly.Memory) {
		const have = memory.buffer.byteLength;
		if (have < parsed.byteLength) {
			try {
				memory.grow((parsed.byteLength - have) / pageBytes);
			} catch (e) {
				throw new ImageChunkError(
					'memory',
					`cannot grow memory to ${parsed.byteLength} bytes: ${message(e)}`
				);
			}
		}
	} else if (memory.byteLength < parsed.byteLength)
		throw new ImageChunkError(
			'memory',
			`memory is ${memory.byteLength} bytes, image needs ${parsed.byteLength}`
		);
	const target = memory instanceof WebAssembly.Memory ? new Uint8Array(memory.buffer) : memory;

	const applied: ImageChunksApplied = { files: 0, pages: 0, bytes: 0 };
	let next = 0;
	let refused: ImageChunkError | undefined;
	const lane = async () => {
		while (!refused) {
			const chunk = parsed.chunks[next++];
			if (!chunk) return;
			let bytes: Uint8Array;
			try {
				bytes = await fetchChunk(chunk.file);
			} catch (e) {
				refused ??= new ImageChunkError(
					'fetch',
					`${chunk.file}: ${message(e)}`,
					applied.bytes
				);
				return;
			}
			const problem = chunkProblem(chunk, bytes);
			if (problem) {
				refused ??= new ImageChunkError(problem.code, problem.reason, applied.bytes);
				return;
			}
			if (refused) return;
			for (let i = 0; i < chunk.pages.length; i++)
				target.set(
					bytes.subarray(i * pageBytes, (i + 1) * pageBytes),
					chunk.pages[i]! * pageBytes
				);
			applied.files += 1;
			applied.pages += chunk.pages.length;
			applied.bytes += bytes.byteLength;
		}
	};
	await Promise.all(Array.from({ length: Math.min(width, parsed.chunks.length) }, lane));
	if (refused) throw refused;
	return applied;
}
