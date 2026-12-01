import assert from 'node:assert/strict';
import { test } from 'vitest';
import { pageHashes, restoreChanged } from '../../../src/memory/defrost.ts';
import { pageHash } from '../../../src/memory/image-chunks.ts';

const page = 65536;

// a seeded generator, so every run dirties the same pages with the same bytes
function prng(seed: number) {
	let state = seed >>> 0;
	return () => {
		state = (state + 0x6d2b79f5) >>> 0;
		let t = state;
		t = Math.imul(t ^ (t >>> 15), t | 1);
		t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
		return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
	};
}

function randomMemory(pages: number, seed: number): Uint8Array {
	const next = prng(seed);
	const out = new Uint8Array(pages * page);
	for (let i = 0; i < out.length; i++) out[i] = Math.floor(next() * 256);
	return out;
}

// overwrites `count` distinct pages with bytes that differ from the image, returns their numbers
function dirty(memory: Uint8Array, pages: number, count: number, seed: number): number[] {
	const next = prng(seed);
	const chosen = new Set<number>();
	while (chosen.size < count) chosen.add(Math.floor(next() * pages));
	for (const p of chosen)
		for (let i = p * page; i < (p + 1) * page; i++)
			memory[i] = (memory[i]! + 1 + (i & 0x7f)) & 0xff;
	return [...chosen].sort((a, b) => a - b);
}

test('restoreChanged makes the covered pages equal the image and copies only the dirty ones', () => {
	const image = randomMemory(16, 1);
	const hashes = pageHashes(image);
	const live = image.slice();
	const dirtied = dirty(live, 16, 5, 2);
	const source = (p: number) => image.subarray(p * page, (p + 1) * page);

	const result = restoreChanged(live, source, hashes);
	assert.deepEqual(result, { scanned: 16, copied: dirtied.length, bytes: dirtied.length * page });
	assert.deepEqual(live, image);
});

test('the copied count equals the dirtied count across clean, sparse and full memories', () => {
	for (const count of [0, 1, 8, 16]) {
		const image = randomMemory(16, 3 + count);
		const hashes = pageHashes(image);
		const live = image.slice();
		dirty(live, 16, count, 9 + count);
		const result = restoreChanged(
			live,
			(p) => image.subarray(p * page, (p + 1) * page),
			hashes
		);
		assert.equal(result.copied, count);
		assert.deepEqual(live, image);
	}
});

test('pageHashes hashes each whole page, at 64 KiB by default and at a smaller size on request', () => {
	const memory = randomMemory(2, 5);
	const coarse = pageHashes(memory);
	assert.deepEqual(coarse, [
		pageHash(memory.subarray(0, page)),
		pageHash(memory.subarray(page, 2 * page))
	]);
	const fine = pageHashes(memory, 4096);
	assert.equal(fine.length, 32);
	assert.equal(fine[5], pageHash(memory.subarray(5 * 4096, 6 * 4096)));
	assert.throws(() => pageHashes(new Uint8Array(page + 4), page), RangeError);
	assert.throws(() => pageHashes(memory, 6), RangeError);
});

test('restoreChanged refuses hashes that name more pages than the memory holds, before any write', () => {
	const image = randomMemory(4, 7);
	const hashes = pageHashes(image);
	const live = new Uint8Array(2 * page);
	live.fill(0x11);
	assert.throws(
		() => restoreChanged(live, (p) => image.subarray(p * page, (p + 1) * page), hashes),
		RangeError
	);
	assert.equal(
		live.every((b) => b === 0x11),
		true
	);
});

test('restoreChanged refuses a source page that does not match its hash and keeps earlier copies', () => {
	const image = randomMemory(4, 11);
	const hashes = pageHashes(image);
	const live = image.slice();
	dirty(live, 4, 2, 12);
	const dirtied = [0, 1, 2, 3].filter(
		(p) => pageHash(live.subarray(p * page, (p + 1) * page)) !== hashes[p]
	);
	const corrupt = dirtied[1]!;
	const source = (p: number) => {
		const bytes = image.slice(p * page, (p + 1) * page);
		if (p === corrupt) bytes[100]! ^= 0xff;
		return bytes;
	};
	assert.throws(() => restoreChanged(live, source, hashes), /does not match its hash/);
	const first = dirtied[0]!;
	assert.deepEqual(
		live.subarray(first * page, (first + 1) * page),
		image.subarray(first * page, (first + 1) * page)
	);
	assert.notDeepEqual(
		live.subarray(corrupt * page, (corrupt + 1) * page),
		image.subarray(corrupt * page, (corrupt + 1) * page)
	);
});

test('restoreChanged works on a WebAssembly.Memory and on a smaller page size', () => {
	const image = randomMemory(3, 13);
	const memory = new WebAssembly.Memory({ initial: 3 });
	new Uint8Array(memory.buffer).set(image);
	const hashes = pageHashes(image, 4096);
	new Uint8Array(memory.buffer)[5 * 4096 + 3]! ^= 0xff;
	const result = restoreChanged(memory, (p) => image.subarray(p * 4096, (p + 1) * 4096), hashes, {
		pageBytes: 4096
	});
	assert.equal(result.scanned, 48);
	assert.equal(result.copied, 1);
	assert.deepEqual(new Uint8Array(memory.buffer), image);
});

test('a page whose change keeps its 32-bit hash is not copied, which is the stated limit', () => {
	// the hash is linear mod 2^32 with multiplier 31, so +1 in word 0 and -31 in word 1 cancel
	const image = new Uint8Array(page);
	const hashes = [pageHash(image)];
	const live = image.slice();
	const view = new DataView(live.buffer);
	view.setInt32(0, 1, true);
	view.setInt32(4, -31, true);
	assert.equal(pageHash(live), pageHash(image));
	const result = restoreChanged(live, () => image, hashes);
	assert.equal(result.copied, 0);
	assert.notDeepEqual(live, image);
});
