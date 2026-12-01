import assert from 'node:assert/strict';
import { expect, test } from 'vitest';
import type { MemoryImage } from '../../../src/memory/bake.ts';
import {
	applyImageChunks,
	chunkImage,
	ImageChunkError,
	imageContext,
	imageVerdict,
	pageHash,
	parseImageIndex,
	type ChunkFetch,
	type ImageIndex
} from '../../../src/memory/image-chunks.ts';

const page = 65536;

// a delta over `total` pages: `pages` are the changed ones, each filled with a per-page pattern
function imageOf(pages: number[], total: number, seed = 1): MemoryImage {
	const data = new Uint8Array(pages.length * page);
	pages.forEach((p, i) => {
		for (let b = 0; b < page; b++) data[i * page + b] = (p * 31 + b * seed + 7) & 0xff;
	});
	return { byteLength: total * page, pages, data };
}

const contextOf = 'generation=1|driver=abc';

// serves chunk files from a map, counting calls and the most that were in flight at once
function serve(files: Record<string, Uint8Array>) {
	let calls = 0;
	let open = 0;
	let widest = 0;
	const fetchChunk: ChunkFetch = async (file) => {
		calls++;
		open++;
		widest = Math.max(widest, open);
		await new Promise((resolve) => setTimeout(resolve, 2));
		open--;
		const bytes = files[file];
		if (!bytes) throw new Error(`no such file ${file}`);
		return bytes.slice();
	};
	return { fetchChunk, calls: () => calls, widest: () => widest };
}

const zeroMemory = (pages: number) => new WebAssembly.Memory({ initial: pages });
const bytesOf = (memory: WebAssembly.Memory) => new Uint8Array(memory.buffer);

test('a chunked image round trips through JSON and writes every page where it belongs', async () => {
	const pages = Array.from({ length: 70 }, (_, i) => i + 3);
	const image = imageOf(pages, 96);
	const { index, files } = chunkImage(image, { context: contextOf, pagesPerChunk: 32 });
	assert.equal(index.chunks.length, 3);
	assert.equal(index.version, 1);
	const parsed = parseImageIndex(JSON.parse(JSON.stringify(index)));
	assert.equal(typeof parsed, 'object', String(parsed));

	const memory = zeroMemory(96);
	const applied = await applyImageChunks(memory, parsed as ImageIndex, async (f) => files[f]!, {
		expect: { context: contextOf }
	});
	assert.deepEqual(applied, { files: 3, pages: 70, bytes: 70 * page });
	const live = bytesOf(memory);
	pages.forEach((p, i) =>
		assert.deepEqual(
			live.subarray(p * page, (p + 1) * page),
			image.data.subarray(i * page, (i + 1) * page)
		)
	);
	assert.equal(
		live.subarray(0, 3 * page).every((b) => b === 0),
		true
	);
});

test('an extent image is version 2 and carries its pages', () => {
	const image = imageOf([0, 1], 4);
	const { index } = chunkImage(image, { context: contextOf, extent: { pages: 4 } });
	assert.equal(index.version, 2);
	assert.deepEqual(index.extent, { pages: 4 });
	assert.equal(typeof parseImageIndex(index), 'object');
});

test('a module digest from the image is carried in the index and checked on apply', async () => {
	const module = 'ab'.repeat(32);
	const image = { ...imageOf([2], 4), module };
	const { index, files } = chunkImage(image, { context: contextOf });
	assert.equal(index.module, module);
	const serving = serve(files);
	await assert.rejects(
		applyImageChunks(zeroMemory(4), index, serving.fetchChunk, {
			expect: { module: 'cd'.repeat(32) }
		}),
		(e: unknown) => e instanceof ImageChunkError && e.code === 'module' && serving.calls() === 0
	);
	await applyImageChunks(zeroMemory(4), index, serving.fetchChunk, { expect: { module } });
});

test('a hash mismatch in the first file refuses before a byte of memory is written', async () => {
	const { index, files } = chunkImage(imageOf([0, 1, 40], 64), {
		context: contextOf,
		pagesPerChunk: 2
	});
	const bad = { ...files, [index.chunks[0]!.file]: files[index.chunks[0]!.file]!.slice() };
	bad[index.chunks[0]!.file]![5]! ^= 0xff;
	const memory = zeroMemory(64);
	await assert.rejects(
		applyImageChunks(memory, index, serve(bad).fetchChunk),
		(e: unknown) => e instanceof ImageChunkError && e.code === 'hash' && e.bytesWritten === 0
	);
	assert.equal(
		bytesOf(memory).every((b) => b === 0),
		true
	);
});

test('a hash mismatch after an earlier file landed reports the bytes written', async () => {
	const { index, files } = chunkImage(imageOf([0, 1, 2, 3], 8), {
		context: contextOf,
		pagesPerChunk: 2
	});
	const bad = { ...files, 'c001.bin': files['c001.bin']!.slice() };
	bad['c001.bin']![0]! ^= 0xff;
	await assert.rejects(
		applyImageChunks(zeroMemory(8), index, serve(bad).fetchChunk, { inFlight: 1 }),
		(e: unknown) =>
			e instanceof ImageChunkError && e.code === 'hash' && e.bytesWritten === 2 * page
	);
});

test('a context mismatch refuses before any fetch or write', async () => {
	const { index, files } = chunkImage(imageOf([1], 4), { context: contextOf });
	const memory = zeroMemory(4);
	const serving = serve(files);
	await assert.rejects(
		applyImageChunks(memory, index, serving.fetchChunk, {
			expect: { context: 'generation=2' }
		}),
		(e: unknown) => e instanceof ImageChunkError && e.code === 'context'
	);
	assert.equal(serving.calls(), 0);
	assert.equal(
		bytesOf(memory).every((b) => b === 0),
		true
	);
});

test('an expectation that names a module the index does not carry is refused', async () => {
	const { index, files } = chunkImage(imageOf([1], 4), { context: contextOf });
	await assert.rejects(
		applyImageChunks(zeroMemory(4), index, serve(files).fetchChunk, {
			expect: { module: 'ab'.repeat(32) }
		}),
		(e: unknown) => e instanceof ImageChunkError && e.code === 'module'
	);
});

test('a heap smaller than the image is refused before any fetch', async () => {
	const { index, files } = chunkImage(imageOf([3], 4), { context: contextOf });
	const serving = serve(files);
	await assert.rejects(
		applyImageChunks(new Uint8Array(2 * page), index, serving.fetchChunk),
		(e: unknown) => e instanceof ImageChunkError && e.code === 'memory'
	);
	assert.equal(serving.calls(), 0);
});

test('a fetch failure names the file and refuses', async () => {
	const { index } = chunkImage(imageOf([3], 4), { context: contextOf });
	await assert.rejects(
		applyImageChunks(zeroMemory(4), index, async () => {
			throw new Error('gone');
		}),
		(e: unknown) =>
			e instanceof ImageChunkError && e.code === 'fetch' && /c000\.bin: gone/.test(e.message)
	);
});

test('at most inFlight files are fetched at once', async () => {
	const pages = Array.from({ length: 12 }, (_, i) => i);
	const { index, files } = chunkImage(imageOf(pages, 12), {
		context: contextOf,
		pagesPerChunk: 2
	});
	const serving = serve(files);
	await applyImageChunks(zeroMemory(12), index, serving.fetchChunk, { inFlight: 2 });
	assert.equal(serving.calls(), 6);
	assert.equal(serving.widest(), 2);
});

test('the default fetches four files at once and the width must be a positive integer', async () => {
	const pages = Array.from({ length: 20 }, (_, i) => i);
	const { index, files } = chunkImage(imageOf(pages, 20), {
		context: contextOf,
		pagesPerChunk: 1
	});
	const serving = serve(files);
	await applyImageChunks(zeroMemory(20), index, serving.fetchChunk);
	assert.equal(serving.widest(), 4);
	await expect(
		applyImageChunks(zeroMemory(20), index, serving.fetchChunk, { inFlight: 0 })
	).rejects.toThrow(RangeError);
});

test('a WebAssembly.Memory smaller than the image grows to fit it', async () => {
	const { index, files } = chunkImage(imageOf([5], 8), { context: contextOf });
	const memory = zeroMemory(1);
	await applyImageChunks(memory, index, serve(files).fetchChunk);
	assert.equal(memory.buffer.byteLength, 8 * page);
	assert.equal(bytesOf(memory)[5 * page], (5 * 31 + 7) & 0xff);
});

test('an image that records globals or table slots cannot be chunked', () => {
	const image = { ...imageOf([0], 2), globals: { 3: 1 } };
	assert.throws(() => chunkImage(image, { context: contextOf }), RangeError);
	const slots = { ...imageOf([0], 2), tableSlots: [4] };
	assert.throws(() => chunkImage(slots, { context: contextOf }), RangeError);
});

test('chunkImage refuses a context its index would not parse', () => {
	assert.throws(() => chunkImage(imageOf([0], 2), { context: '' }), RangeError);
	assert.throws(() => chunkImage(imageOf([0], 2), { context: 'x'.repeat(4097) }), RangeError);
});

test('an index that is wrong in any field is refused with a reason', () => {
	const { index } = chunkImage(imageOf([0, 1], 4), { context: contextOf, pagesPerChunk: 1 });
	const clone = () => JSON.parse(JSON.stringify(index)) as ImageIndex;
	const cases: Array<[string, (v: any) => void]> = [
		['not an object', () => {}],
		['a page size other than 64 KiB', (v) => (v.pageBytes = 4096)],
		['a byteLength that is not whole pages', (v) => (v.byteLength = page + 1)],
		['a byteLength over 65536 pages', (v) => (v.byteLength = 65537 * page)],
		['an empty byteLength', (v) => (v.byteLength = 0)],
		['an empty context', (v) => (v.context = '')],
		['a context over 4096 bytes', (v) => (v.context = 'x'.repeat(4097))],
		['a missing chunk list', (v) => delete v.chunks],
		['a missing stream list', (v) => delete v.streams],
		['a truncated hash list', (v) => v.chunks[0].hashes.pop()],
		['a hash that is not 32 bits', (v) => (v.chunks[0].hashes[0] = 2 ** 31)],
		['a page beyond the memory', (v) => (v.chunks[1].pages[0] = 4)],
		['pages out of order', (v) => (v.chunks[0].pages = [1, 0])],
		['a page in two chunks', (v) => (v.chunks[1].pages = [0])],
		['a file name that is not a chunk', (v) => (v.chunks[0].file = '../x.bin')],
		['a repeated file name', (v) => (v.chunks[1].file = v.chunks[0].file)],
		['version 2 without an extent', (v) => (v.version = 2)],
		['an extent that is not the memory', (v) => ((v.version = 2), (v.extent = { pages: 3 }))],
		['a module that is not hex', (v) => (v.module = 'XY')]
	];
	for (const [label, mutate] of cases) {
		const value = label === 'not an object' ? null : clone();
		if (label !== 'not an object') mutate(value);
		const parsed = parseImageIndex(value);
		assert.equal(typeof parsed, 'string', `${label} should be refused`);
	}
	assert.equal(typeof parseImageIndex(clone()), 'object');
});

test('imageContext sorts its parts and refuses a separator that would merge two keys', () => {
	assert.equal(
		imageContext({ settings: 's1', generation: 'g', driver: 'd' }),
		'driver=d|generation=g|settings=s1'
	);
	assert.throws(() => imageContext({ 'a=b': 'c' }), RangeError);
	assert.throws(() => imageContext({ a: 'x|y' }), RangeError);
	assert.throws(() => imageContext({}), RangeError);
});

test('imageVerdict names why an image is not used', () => {
	const { index } = chunkImage(imageOf([0], 2), { context: contextOf });
	assert.deepEqual(imageVerdict(undefined, { context: contextOf }), {
		use: false,
		reason: 'no image is published'
	});
	assert.deepEqual(imageVerdict(index, { context: 'other' }), {
		use: false,
		reason: 'context differs'
	});
	assert.deepEqual(imageVerdict(index, { context: contextOf }), { use: true });
});

test('pageHash is stable, changes with one byte, and ignores where the view starts', () => {
	const bytes = new Uint8Array(page);
	for (let i = 0; i < page; i++) bytes[i] = (i * 13) & 0xff;
	const hash = pageHash(bytes);
	assert.equal(pageHash(bytes.slice()), hash);
	const changed = bytes.slice();
	changed[777]! ^= 1;
	assert.notEqual(pageHash(changed), hash);
	const buffer = new Uint8Array(page + 1);
	buffer.set(bytes, 1);
	assert.equal(pageHash(buffer.subarray(1)), hash);
});
