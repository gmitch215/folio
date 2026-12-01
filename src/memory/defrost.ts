import { pageHash } from './image-chunks.ts';
import { pageBytes as wasmPageBytes } from './pages.ts';

/** What a restore did: pages whose hash was checked, pages copied and bytes copied. */
export type DefrostResult = { scanned: number; copied: number; bytes: number };

/** The page size for the hashes and the copy; a positive multiple of 4, default 64 KiB. */
export type DefrostOptions = { pageBytes?: number };

function viewOf(memory: Uint8Array | WebAssembly.Memory): Uint8Array {
	return memory instanceof WebAssembly.Memory ? new Uint8Array(memory.buffer) : memory;
}

function checkPageSize(size: number): void {
	if (!Number.isInteger(size) || size < 4 || size % 4 !== 0)
		throw new RangeError('pageBytes must be a positive multiple of 4');
}

/** The `pageHash` of each whole page of memory, in page order. */
export function pageHashes(
	memory: Uint8Array | WebAssembly.Memory,
	pageSize = wasmPageBytes
): number[] {
	checkPageSize(pageSize);
	const view = viewOf(memory);
	if (view.byteLength % pageSize !== 0)
		throw new RangeError(
			`memory is ${view.byteLength} bytes, not a whole number of ${pageSize}-byte pages`
		);
	const out: number[] = new Array(view.byteLength / pageSize);
	for (let page = 0; page < out.length; page++)
		out[page] = pageHash(view.subarray(page * pageSize, (page + 1) * pageSize));
	return out;
}

/**
 * Brings the first `hashes.length` pages of memory back to an image. Each live page is hashed and
 * compared with `hashes`; a page whose hash differs is replaced by `source(page)`. A source page
 * that does not match its hash is refused, and a throw leaves the pages copied before it in place.
 *
 * The copy decision is the hash alone. A page whose change keeps its 32-bit hash is not copied.
 */
export function restoreChanged(
	memory: Uint8Array | WebAssembly.Memory,
	source: (page: number) => Uint8Array,
	hashes: readonly number[],
	options: DefrostOptions = {}
): DefrostResult {
	const size = options.pageBytes ?? wasmPageBytes;
	checkPageSize(size);
	const view = viewOf(memory);
	if (hashes.length * size > view.byteLength)
		throw new RangeError(
			`hashes name ${hashes.length} pages, memory holds ${Math.floor(view.byteLength / size)}`
		);
	const out: DefrostResult = { scanned: hashes.length, copied: 0, bytes: 0 };
	for (let page = 0; page < hashes.length; page++) {
		const at = page * size;
		if (pageHash(view.subarray(at, at + size)) === hashes[page]) continue;
		const bytes = source(page);
		if (bytes.byteLength !== size)
			throw new RangeError(
				`source page ${page} is ${bytes.byteLength} bytes, expected ${size}`
			);
		if (pageHash(bytes) !== hashes[page])
			throw new RangeError(`source page ${page} does not match its hash`);
		view.set(bytes, at);
		out.copied += 1;
		out.bytes += size;
	}
	return out;
}
