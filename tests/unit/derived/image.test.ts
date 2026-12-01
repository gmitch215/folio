import assert from 'node:assert/strict';
import { expect, test } from 'vitest';
import { createPageCodec, createPageDecoder, DerivedError } from '../../../src/derived/codec.ts';
import { blockBytes, blockKind, decodeDerived, encodeDerived } from '../../../src/derived/image.ts';

const codec = createPageCodec();
const decoder = createPageDecoder();

function rng(seed: number): () => number {
	let s = seed >>> 0;
	return () => {
		s = (Math.imul(s, 1664525) + 1013904223) >>> 0;
		return s;
	};
}

function structured(seed: number): Uint8Array {
	const next = rng(seed);
	const page = new Uint8Array(blockBytes);
	const view = new DataView(page.buffer);
	for (let i = 0; i < blockBytes / 8; i++)
		if (i % 7 !== 0) view.setBigUint64(i * 8, BigInt(next() % 5000) << 3n, true);
	return page;
}

test('a zero page is one byte', () => {
	const block = encodeDerived(codec, new Uint8Array(blockBytes));
	assert.equal(block.length, 1);
	assert.equal(blockKind(block), 'zero');
	assert.deepEqual(decodeDerived(decoder, block), new Uint8Array(blockBytes));
});

test('a structured page round-trips as a key block and shrinks', () => {
	const page = structured(1);
	const block = encodeDerived(codec, page, { index: 3 });
	assert.equal(blockKind(block), 'key');
	assert.ok(block.length < blockBytes / 2);
	assert.deepEqual(decodeDerived(decoder, block, { index: 3 }), page);
});

test('a lightly edited page is a delta that stores only the changed codec pages', () => {
	const parent = structured(2);
	const page = parent.slice();
	page[100] = page[100]! ^ 0xff;
	page[40000] = page[40000]! ^ 0x01;
	const block = encodeDerived(codec, page, { parent, index: 9 });
	assert.equal(blockKind(block), 'delta');
	assert.ok(block.length < 200, `delta was ${block.length} bytes`);
	assert.deepEqual(decodeDerived(decoder, block, { parent, index: 9 }), page);
});

test('an unchanged page is a delta of header size', () => {
	const parent = structured(3);
	const block = encodeDerived(codec, parent.slice(), { parent });
	assert.equal(blockKind(block), 'delta');
	assert.equal(block.length, 33);
	assert.deepEqual(decodeDerived(decoder, block, { parent }), parent);
});

test('random bytes fall to a raw block of 65,537 bytes', () => {
	const next = rng(4);
	const page = new Uint8Array(blockBytes);
	for (let i = 0; i < page.length; i++) page[i] = next() >>> 24;
	const block = encodeDerived(codec, page);
	assert.equal(blockKind(block), 'raw');
	assert.equal(block.length, blockBytes + 1);
	assert.deepEqual(decodeDerived(decoder, block), page);
});

test('the module image predicts pages the program has not written', () => {
	const image = new Uint8Array(blockBytes * 2);
	image.set(structured(5), 0);
	image.set(structured(6), blockBytes);
	const page = image.slice(blockBytes);
	page[7] = page[7]! ^ 0x55;
	const block = encodeDerived(codec, page, { index: 1, module: image });
	assert.ok(block.length < 2000, `module block was ${block.length} bytes`);
	assert.deepEqual(decodeDerived(decoder, block, { index: 1, module: image }), page);
	expect(() => decodeDerived(decoder, block, { index: 1 })).toThrow(DerivedError);
});

test('a module image shorter than a page predicts the part it covers', () => {
	const image = structured(7).subarray(0, 6000);
	const page = new Uint8Array(blockBytes);
	page.set(image);
	page[5000] = page[5000]! ^ 1;
	const block = encodeDerived(codec, page, { index: 0, module: image });
	assert.deepEqual(decodeDerived(decoder, block, { index: 0, module: image }), page);
});

test('a delta block cannot decode without its parent', () => {
	const parent = structured(8);
	const page = parent.slice();
	page[1] = page[1]! ^ 3;
	const block = encodeDerived(codec, page, { parent });
	try {
		decodeDerived(decoder, block);
		assert.fail('decoded a delta without its parent');
	} catch (e) {
		assert.equal((e as DerivedError).code, 'context');
	}
});

test('malformed blocks and sizes are refused', () => {
	expect(() => encodeDerived(codec, new Uint8Array(10))).toThrow(DerivedError);
	expect(() =>
		encodeDerived(codec, new Uint8Array(blockBytes), { parent: new Uint8Array(3) })
	).toThrow(DerivedError);
	expect(() => decodeDerived(decoder, new Uint8Array(0))).toThrow(DerivedError);
	expect(() => decodeDerived(decoder, Uint8Array.of(9))).toThrow(DerivedError);
	expect(() => decodeDerived(decoder, Uint8Array.of(2, 0))).toThrow(DerivedError);
	expect(() => decodeDerived(decoder, new Uint8Array(100).fill(3))).toThrow(DerivedError);
	const block = encodeDerived(codec, structured(9));
	expect(() => decodeDerived(decoder, block.subarray(0, block.length - 3))).toThrow(DerivedError);
	const padded = new Uint8Array(block.length + 2);
	padded.set(block);
	expect(() => decodeDerived(decoder, padded)).toThrow(DerivedError);
	expect(() => decodeDerived(decoder, block.subarray(0, 10))).toThrow(DerivedError);
});

function crossPage(seed: number): Uint8Array {
	// sixteen codec pages that repeat one 600-byte record at shifting offsets, which only a window over
	// the whole block can see
	const next = rng(seed);
	const record = new Uint8Array(600);
	for (let i = 0; i < record.length; i++) record[i] = next() >>> 24;
	const page = new Uint8Array(blockBytes);
	for (let at = 0; at < blockBytes; at += 600 + (next() % 50))
		page.set(record.subarray(0, Math.min(600, blockBytes - at)), at);
	return page;
}

test('a block with repeats across its codec pages is stored as one zstd frame', () => {
	const page = crossPage(21);
	const block = encodeDerived(codec, page, { index: 4 });
	assert.equal(blockKind(block), 'zstd');
	assert.ok(block.length < blockBytes / 8, `zstd block was ${block.length} bytes`);
	assert.deepEqual(decodeDerived(decoder, block, { index: 4 }), page);
	const off = encodeDerived(codec, page, { index: 4, zstdLevel: 0 });
	assert.notEqual(blockKind(off), 'zstd');
	assert.ok(off.length > block.length);
});

test('every zstd level from 1 to 12 compresses and decodes a block', () => {
	const page = crossPage(22);
	for (let level = 1; level <= 12; level++) {
		const frame = codec.encodeBlock(page, level);
		const out = new Uint8Array(blockBytes);
		decoder.decodeBlock(frame, out);
		assert.deepEqual(out, page, `level ${level}`);
	}
});

test('a higher level is not larger on repetitive data', () => {
	const page = crossPage(23);
	assert.ok(codec.encodeBlock(page, 12).length <= codec.encodeBlock(page, 1).length);
});

test('block compression refuses a bad level, a bad size and a decoder', () => {
	const page = crossPage(24);
	expect(() => codec.encodeBlock(page, 0)).toThrow(RangeError);
	expect(() => codec.encodeBlock(page, 13)).toThrow(RangeError);
	expect(() => codec.encodeBlock(new Uint8Array(100), 3)).toThrow(DerivedError);
	expect(() => decoder.decodeBlock(new Uint8Array(0), new Uint8Array(blockBytes))).toThrow(
		DerivedError
	);
	expect(() =>
		decoder.decodeBlock(new Uint8Array(10).fill(7), new Uint8Array(blockBytes))
	).toThrow(DerivedError);
	expect(() => decoder.decodeBlock(codec.encodeBlock(page, 3), new Uint8Array(10))).toThrow(
		DerivedError
	);
});

test('alternating block and page compression keeps the persistent pool fixed', () => {
	const fresh = createPageCodec();
	const page = crossPage(25);
	fresh.encode(page.subarray(0, 4096));
	fresh.encodeBlock(page, 12);
	const first = fresh.stats();
	for (let i = 0; i < 400; i++) {
		fresh.encode(page.subarray(i * 10, i * 10 + 4096));
		fresh.encodeBlock(page, 1 + (i % 12));
	}
	const later = fresh.stats();
	assert.equal(later.persistUsed, first.persistUsed);
	assert.equal(later.memory, first.memory);
});

test('a page with many small changes against its parent is stored as a compressed xor', () => {
	const parent = structured(31);
	const page = parent.slice();
	const next = rng(32);
	for (let i = 0; i < 6000; i++) {
		const at = next() % blockBytes;
		page[at] = page[at]! ^ (1 + (next() % 3));
	}
	const block = encodeDerived(codec, page, { parent, index: 2, objective: 'bytes' });
	assert.ok(['xor', 'delta'].includes(blockKind(block)!));
	assert.deepEqual(decodeDerived(decoder, block, { parent, index: 2 }), page);
	const v1 = {
		...codec,
		encode: (p: Uint8Array, c?: Parameters<typeof codec.encode>[1]) =>
			codec.encode(p, c, { objective: 'v1' })
	};
	const v1Block = encodeDerived(v1, page, { parent, index: 2, objective: 'v1' });
	assert.ok(block.length < v1Block.length, `${block.length} against ${v1Block.length}`);
	try {
		decodeDerived(decoder, block, { index: 2 });
		assert.fail('decoded an xor block without its parent');
	} catch (e) {
		assert.equal((e as DerivedError).code, 'context');
	}
});

test('decoding into a buffer gives the same page for every block kind and leaves nothing of the old bytes', () => {
	const next = rng(77);
	const noise = new Uint8Array(blockBytes);
	for (let i = 0; i < blockBytes; i++) noise[i] = next() >>> 24;
	const parent = structured(5);
	const child = parent.slice();
	child[100] = child[100]! ^ 1;
	child[40000] = child[40000]! ^ 2;
	const cases: [Uint8Array, { parent?: Uint8Array; zstdLevel?: number }][] = [
		[new Uint8Array(blockBytes), {}],
		[noise, {}],
		[structured(1), { zstdLevel: 0 }],
		[structured(2), {}],
		[child, { parent }],
		[child, { parent, zstdLevel: 0 }]
	];
	const kinds = new Set<string | undefined>();
	for (const [page, context] of cases) {
		const block = encodeDerived(codec, page, { index: 3, ...context });
		kinds.add(blockKind(block));
		const into = new Uint8Array(blockBytes).fill(0xaa);
		const out = decodeDerived(decoder, block, { index: 3, parent: context.parent }, into);
		assert.equal(out, into);
		assert.deepEqual(into, page);
		assert.deepEqual(decodeDerived(decoder, block, { index: 3, parent: context.parent }), page);
	}
	expect(kinds.size).toBeGreaterThanOrEqual(4);
	expect(() => decodeDerived(decoder, Uint8Array.of(2), {}, new Uint8Array(10))).toThrow(
		DerivedError
	);
});
