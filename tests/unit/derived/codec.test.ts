import assert from 'node:assert/strict';
import { expect, test } from 'vitest';
import {
	codecPageBytes,
	createPageCodec,
	createPageDecoder,
	DerivedError,
	frameMember,
	isZeroPage
} from '../../../src/derived/codec.ts';

const P = codecPageBytes;

function rng(seed: number): () => number {
	let s = seed >>> 0;
	return () => {
		s = (Math.imul(s, 1664525) + 1013904223) >>> 0;
		return s;
	};
}

function random(seed: number): Uint8Array {
	const next = rng(seed);
	const page = new Uint8Array(P);
	for (let i = 0; i < P; i++) page[i] = next() >>> 24;
	return page;
}

function words32(step: number): Uint8Array {
	const page = new Uint8Array(P);
	const view = new DataView(page.buffer);
	for (let i = 0; i < P / 4; i++) view.setUint32(i * 4, 0x1000 + i * step, true);
	return page;
}

function words64(step: number): Uint8Array {
	const page = new Uint8Array(P);
	const view = new DataView(page.buffer);
	for (let i = 0; i < P / 8; i++) view.setBigUint64(i * 8, 0x100000000n + BigInt(i * step), true);
	return page;
}

function text(): Uint8Array {
	const page = new Uint8Array(P);
	const phrase = new TextEncoder().encode('the quick brown fox jumps over the lazy dog; ');
	for (let i = 0; i < P; i++) page[i] = phrase[i % phrase.length]!;
	for (let i = 0; i < P; i += 97) page[i] = page[i]! ^ (i & 0xff);
	return page;
}

const codec = createPageCodec();
const decoder = createPageDecoder();

function roundTrip(page: Uint8Array, context?: Parameters<typeof codec.encode>[1]) {
	const frame = codec.encode(page, context);
	const back = new Uint8Array(P);
	codec.decode(frame, back, context);
	assert.deepEqual(back, page);
	const only = new Uint8Array(P);
	decoder.decode(frame, only, context);
	assert.deepEqual(only, page);
	return frame;
}

test('a zero page is a four byte frame', () => {
	const frame = roundTrip(new Uint8Array(P));
	assert.equal(frameMember(frame), 'zero');
	assert.equal(frame.length, 4);
});

test('a constant page costs a few bytes', () => {
	const page = new Uint8Array(P).fill(0xa5);
	const frame = roundTrip(page);
	assert.equal(frameMember(frame), 'const');
	assert.ok(frame.length <= 8);
});

test('a page equal to the module page uses the module member', () => {
	const module = random(1);
	const frame = roundTrip(module.slice(), { module, index: 7 });
	assert.equal(frameMember(frame), 'module');
	assert.equal(frame.length, 4);
});

test('a few edited bytes against the module page stay small', () => {
	const module = random(2);
	const page = module.slice();
	page[10] = page[10]! ^ 0xff;
	page[3000] = page[3000]! ^ 0x01;
	const frame = roundTrip(page, { module });
	assert.equal(frameMember(frame), 'module');
	assert.ok(frame.length < 40);
});

test('a page close to its parent uses the temporal member', () => {
	const parent = random(3);
	const page = parent.slice();
	for (let i = 0; i < 12; i++) page[i * 300] = page[i * 300]! ^ 0x5a;
	const frame = roundTrip(page, { parent });
	assert.equal(frameMember(frame), 'temporal');
	assert.ok(frame.length < 200);
});

test('counter words use the 32-bit word member', () => {
	const frame = roundTrip(words32(3));
	assert.equal(frameMember(frame), 'w32');
	assert.ok(frame.length < P / 2);
});

test('counter words of 64 bits use the 64-bit word member', () => {
	const frame = roundTrip(words64(8));
	assert.equal(frameMember(frame), 'w64');
	assert.ok(frame.length < P / 2);
});

test('repetitive text falls to zstd', () => {
	const frame = roundTrip(text());
	assert.equal(frameMember(frame), 'zstd');
	assert.ok(frame.length < P / 4);
});

test('random bytes fall back to raw at 4,100 bytes', () => {
	const frame = roundTrip(random(4));
	assert.equal(frameMember(frame), 'raw');
	assert.equal(frame.length, P + 4);
});

test('pages round-trip across many shapes and indexes', () => {
	const module = random(5);
	for (let seed = 0; seed < 64; seed++) {
		const next = rng(seed + 100);
		const page = module.slice();
		const edits = next() % 40;
		for (let i = 0; i < edits; i++) page[next() % P] = next() >>> 24;
		const parent = seed % 2 === 0 ? page.slice() : undefined;
		if (parent) for (let i = 0; i < 5; i++) parent[next() % P] = parent[next() % P]! ^ 0x33;
		roundTrip(page, { module, parent, index: seed });
	}
});

test('a frame that used the parent cannot decode without it', () => {
	const parent = random(6);
	const page = parent.slice();
	page[1] = page[1]! ^ 1;
	const frame = codec.encode(page, { parent });
	assert.equal(frameMember(frame), 'temporal');
	expect(() => codec.decode(frame, new Uint8Array(P))).toThrow(DerivedError);
	try {
		codec.decode(frame, new Uint8Array(P));
	} catch (e) {
		assert.equal((e as DerivedError).code, 'context');
	}
});

test('a frame that used the module page cannot decode without it', () => {
	const module = random(7);
	const frame = codec.encode(module.slice(), { module });
	try {
		codec.decode(frame, new Uint8Array(P));
		assert.fail('decoded without the module page');
	} catch (e) {
		assert.equal((e as DerivedError).code, 'context');
	}
});

test('malformed frames are refused with a typed error', () => {
	const into = new Uint8Array(P);
	const refuse = (frame: Uint8Array, code: string) => {
		try {
			codec.decode(frame, into);
			assert.fail('decoded a bad frame');
		} catch (e) {
			assert.ok(e instanceof DerivedError);
			assert.equal(e.code, code);
		}
	};
	refuse(new Uint8Array(2), 'frame');
	refuse(new Uint8Array(5000), 'frame');
	refuse(new Uint8Array([99, 0, 0, 0, 1]), 'frame');
	const raw = codec.encode(random(8));
	refuse(raw.subarray(0, raw.length - 1), 'frame');
	const z = codec.encode(text());
	const bad = z.slice();
	bad[6] = bad[6]! ^ 0xff;
	bad[7] = bad[7]! ^ 0xff;
	refuse(bad, 'frame');
});

test('wrong sized inputs are refused', () => {
	const into = new Uint8Array(P);
	expect(() => codec.encode(new Uint8Array(10))).toThrow(DerivedError);
	expect(() => codec.encode(new Uint8Array(P), { parent: new Uint8Array(5) })).toThrow(
		DerivedError
	);
	expect(() => codec.decode(codec.encode(new Uint8Array(P)), new Uint8Array(3))).toThrow(
		DerivedError
	);
	expect(() => decoder.decode(new Uint8Array(P + 4), into)).toThrow(DerivedError);
});

test('a decoder cannot encode', () => {
	expect(() => (decoder as unknown as typeof codec).encode(new Uint8Array(P))).toThrow(
		DerivedError
	);
});

test('the persistent pool stops growing after the first pages', () => {
	const fresh = createPageCodec();
	fresh.encode(text());
	const first = fresh.stats();
	for (let i = 0; i < 200; i++) fresh.encode(text());
	const later = fresh.stats();
	assert.equal(later.persistUsed, first.persistUsed);
	assert.equal(later.memory, first.memory);
	assert.ok(later.scratchPeak < 16 * 1024);
});

test('isZeroPage handles aligned and unaligned views', () => {
	const big = new Uint8Array(P + 1);
	assert.ok(isZeroPage(big.subarray(1)));
	assert.ok(isZeroPage(big.subarray(0, P)));
	big[P] = 1;
	assert.ok(!isZeroPage(big.subarray(1)));
	const page = new Uint8Array(P);
	page[P - 1] = 1;
	assert.ok(!isZeroPage(page));
});
