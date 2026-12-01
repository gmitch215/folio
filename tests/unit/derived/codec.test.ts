import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { expect, test } from 'vitest';
import {
	codecPageBytes,
	createPageCodec,
	createPageDecoder,
	DerivedError,
	frameMember,
	isZeroPage
} from '../../../src/derived/codec.ts';
import { type CorpusCase, corpusCase, rng as seeded } from './corpus.ts';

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

const bytes = { objective: 'bytes' } as const;

function roundTrip(
	page: Uint8Array,
	context?: Parameters<typeof codec.encode>[1],
	options?: Parameters<typeof codec.encode>[2]
) {
	const frame = codec.encode(page, context, options);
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
	const frame = roundTrip(page, undefined, bytes);
	assert.equal(frameMember(frame), 'xr');
	assert.equal(frame.length, 5);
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
	assert.equal(frameMember(frame), 'xr');
	assert.ok(frame.length < 40);
});

test('a page close to its parent stays small', () => {
	const parent = random(3);
	const page = parent.slice();
	for (let i = 0; i < 12; i++) page[i * 300] = page[i * 300]! ^ 0x5a;
	const frame = roundTrip(page, { parent });
	assert.equal(frameMember(frame), 'xr');
	assert.ok(frame.length < 200);
});

test('the v1 objective keeps the v1 members', () => {
	const parent = random(3);
	const page = parent.slice();
	for (let i = 0; i < 12; i++) page[i * 300] = page[i * 300]! ^ 0x5a;
	const frame = codec.encode(page, { parent }, { objective: 'v1' });
	assert.equal(frameMember(frame), 'temporal');
	const constant = codec.encode(new Uint8Array(P).fill(0xa5), undefined, { objective: 'v1' });
	assert.equal(frameMember(constant), 'const');
});

test('counter words use the word residual member', () => {
	const frame = roundTrip(words32(3), undefined, bytes);
	assert.equal(frameMember(frame), 'wr');
	assert.ok(frame.length < P / 2);
});

test('counter words of 64 bits use the word residual member', () => {
	const frame = roundTrip(words64(8), undefined, bytes);
	assert.equal(frameMember(frame), 'wr');
	assert.ok(frame.length < P / 2);
});

test('the v1 objective keeps the 32-bit and 64-bit word members', () => {
	assert.equal(frameMember(codec.encode(words32(3), undefined, { objective: 'v1' })), 'w32');
	assert.equal(frameMember(codec.encode(words64(8), undefined, { objective: 'v1' })), 'w64');
});

test('repetitive text uses the byte-plane member', () => {
	const frame = roundTrip(text(), undefined, bytes);
	assert.equal(frameMember(frame), 'shuffle');
	assert.ok(frame.length < P / 4);
	assert.equal(frameMember(codec.encode(text(), undefined, { objective: 'v1' })), 'zstd');
});

function rotated(parent: Uint8Array): Uint8Array {
	const page = new Uint8Array(P);
	page.set(parent.subarray(1000), 0);
	page.set(parent.subarray(0, 1000), P - 1000);
	return page;
}

// the parent cut into 24-byte chunks and put back in another order: each chunk is too short for
// dm to copy, so the zstd prefix wins
function chunked(parent: Uint8Array): Uint8Array {
	const page = parent.slice();
	const next = rng(77);
	const chunks = Math.floor(P / 24);
	const order = [...Array(chunks).keys()];
	for (let i = chunks - 1; i > 0; i--) {
		const j = next() % (i + 1);
		[order[i], order[j]] = [order[j]!, order[i]!];
	}
	order.forEach((from, to) => page.set(parent.subarray(from * 24, from * 24 + 24), to * 24));
	return page;
}

test('a page that is its parent rotated uses the displaced-match member', () => {
	const parent = random(9);
	const frame = roundTrip(rotated(parent), { parent }, bytes);
	assert.equal(frameMember(frame), 'dm');
	assert.ok(frame.length < 64);
	expect(() => codec.decode(frame, new Uint8Array(P))).toThrow(DerivedError);
});

test('a page of short parent chunks in another order uses the zstd member with the parent as prefix', () => {
	const parent = random(9);
	const frame = roundTrip(chunked(parent), { parent }, bytes);
	assert.equal(frameMember(frame), 'zref');
	assert.ok(frame.length < P / 8);
	expect(() => codec.decode(frame, new Uint8Array(P))).toThrow(DerivedError);
});

test('a block moved inside the page costs a few bytes with dm and tens with xr', () => {
	const parent = random(10);
	const page = parent.slice();
	page.set(parent.subarray(500, 564), 600);
	const frame = roundTrip(page, { parent }, bytes);
	assert.equal(frameMember(frame), 'dm');
	const fast = roundTrip(page, { parent });
	assert.equal(frameMember(fast), 'xr');
	assert.ok(frame.length * 3 < fast.length);
	for (const objective of ['fast', 'v1'] as const)
		assert.notEqual(frameMember(codec.encode(page, { parent }, { objective })), 'dm');
});

test('a copy from another offset of the module page uses dm and needs the module to decode', () => {
	const parent = random(11);
	const module = random(12);
	const page = parent.slice();
	page.set(module.subarray(1500, 1700), 300);
	const frame = roundTrip(page, { parent, module }, bytes);
	assert.equal(frameMember(frame), 'dm');
	assert.ok(frame.length < 64);
	try {
		codec.decode(frame, new Uint8Array(P), { parent });
		assert.fail('decoded without the module page');
	} catch (e) {
		assert.equal((e as DerivedError).code, 'context');
	}
});

test('moved blocks use dm up to a few ops, and many of them round-trip through whichever member wins', () => {
	const parent = random(13);
	const moved = (count: number): Uint8Array => {
		const page = parent.slice();
		for (let i = 0; i < count; i++)
			page.set(parent.subarray((i * 211 + 5) % (P - 48)).subarray(0, 48), 64 + i * 96);
		return page;
	};
	const few = roundTrip(moved(16), { parent }, bytes);
	assert.equal(frameMember(few), 'dm');
	assert.ok(few[1]! <= 32);
	const many = roundTrip(moved(40), { parent }, bytes);
	assert.ok(many.length < roundTrip(moved(40), { parent }).length);
});

test('an unchanged page and a random page do not use dm', () => {
	const parent = random(14);
	assert.notEqual(frameMember(roundTrip(parent.slice(), { parent }, bytes)), 'dm');
	assert.notEqual(frameMember(roundTrip(random(15), { parent }, bytes)), 'dm');
});

test('the displaced-match index is freed after each page', () => {
	const fresh = createPageCodec();
	const parent = random(16);
	fresh.encode(rotated(parent), { parent }, bytes);
	const first = fresh.stats();
	assert.ok(first.dmScratch > 0 && first.dmScratch < 16 * 1024 * 1024);
	for (let i = 0; i < 200; i++) fresh.encode(rotated(parent), { parent }, bytes);
	const later = fresh.stats();
	assert.equal(later.memory, first.memory);
	assert.equal(later.dmScratch, first.dmScratch);
	assert.equal(later.dmSkipped, 0);
	assert.equal(createPageDecoder().stats().dmScratch, 0);
});

test('counter words with a second difference use the word residual member', () => {
	const page = new Uint8Array(P);
	const view = new DataView(page.buffer);
	for (let i = 0; i < P / 4; i++) view.setUint32(i * 4, (3 * i * i + 17 * i + 5) >>> 0, true);
	const frame = roundTrip(page, undefined, bytes);
	assert.equal(frameMember(frame), 'wr');
	assert.ok(frame.length < 64);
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
	assert.equal(frameMember(frame), 'xr');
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

const v1Members = new Set(['zero', 'const', 'module', 'temporal', 'w32', 'w64', 'zstd', 'raw']);

interface GoldenCase {
	id: number;
	member: string;
	frame: string;
}

const golden = JSON.parse(readFileSync(new URL('./golden-v1.json', import.meta.url), 'utf8')) as {
	cases: GoldenCase[];
};

function contextOf(c: CorpusCase) {
	return { index: c.index, parent: c.parent, module: c.module };
}

test('every golden v1 frame still decodes to its page', () => {
	for (const g of golden.cases) {
		const c = corpusCase(g.id);
		const out = new Uint8Array(P);
		decoder.decode(new Uint8Array(Buffer.from(g.frame, 'base64')), out, contextOf(c));
		assert.deepEqual(out, c.page, `case ${g.id}`);
	}
});

test('the v1 objective reproduces the golden v1 frames byte for byte', () => {
	for (const g of golden.cases) {
		const c = corpusCase(g.id);
		const frame = codec.encode(c.page, contextOf(c), { objective: 'v1' });
		assert.deepEqual(frame, new Uint8Array(Buffer.from(g.frame, 'base64')), `case ${g.id}`);
	}
});

test('the v2 encoder never returns a longer frame than the golden v1 frame', () => {
	for (const g of golden.cases) {
		const c = corpusCase(g.id);
		const want = new Uint8Array(Buffer.from(g.frame, 'base64'));
		const frame = codec.encode(c.page, contextOf(c));
		assert.ok(frame.length <= want.length, `case ${g.id}: ${frame.length} > ${want.length}`);
		if (v1Members.has(frameMember(frame)!)) assert.deepEqual(frame, want, `case ${g.id}`);
	}
});

test('the v2 catalog is never larger than v1 page by page, over 2,400 pages and parent chains', () => {
	const wins: Record<string, number> = {};
	const check = (page: Uint8Array, context: Parameters<typeof codec.encode>[1]) => {
		const frame = codec.encode(page, context, bytes);
		const v1 = codec.encode(page, context, { objective: 'v1' });
		assert.ok(frame.length <= v1.length, `${frame.length} > ${v1.length}`);
		const fast = codec.encode(page, context);
		assert.ok(fast.length <= v1.length, `fast ${fast.length} > ${v1.length}`);
		const back = new Uint8Array(P);
		decoder.decode(frame, back, context);
		assert.deepEqual(back, page);
		const member = frameMember(frame)!;
		wins[member] = (wins[member] ?? 0) + 1;
	};
	for (let id = 0; id < 2000; id++) {
		const c = corpusCase(id);
		check(c.page, contextOf(c));
	}
	for (let chain = 0; chain < 40; chain++) {
		const next = seeded(7000 + chain);
		let prev = corpusCase(chain).page;
		for (let step = 0; step < 16; step++) {
			const page = prev.slice();
			for (let e = 0; e < 1 + (next() % 200); e++) page[next() % P] = next() & 0xff;
			check(page, { parent: prev, index: chain * 16 + step });
			prev = page;
		}
	}
	const base = random(9);
	check(rotated(base), { parent: base });
	check(chunked(base), { parent: base });
	for (const member of ['xr', 'wr', 'dm', 'zref', 'shuffle'])
		assert.ok((wins[member] ?? 0) > 0, member);
});

test('a hostile v2 frame is refused with a typed error or decodes, and never traps', () => {
	const into = new Uint8Array(P);
	const seen: Record<string, number> = {};
	const hostile = (
		id: number,
		page: Uint8Array,
		context: Parameters<typeof codec.encode>[1]
	): void => {
		const frame = codec.encode(page, context, bytes);
		const member = frameMember(frame)!;
		if (!['xr', 'wr', 'dm', 'zref', 'shuffle'].includes(member)) return;
		if ((seen[member] ?? 0) >= 12) return;
		seen[member] = (seen[member] ?? 0) + 1;
		for (let cut = 0; cut < frame.length; cut++) {
			expect(() => decoder.decode(frame.subarray(0, cut), into, context)).toThrow(
				DerivedError
			);
		}
		const bits = member === 'dm' ? 8 * frame.length : 8 * Math.min(frame.length, 6);
		for (let bit = 0; bit < bits; bit++) {
			const bad = frame.slice();
			bad[bit >> 3] = bad[bit >> 3]! ^ (0x80 >> (bit & 7));
			try {
				decoder.decode(bad, into, context);
			} catch (e) {
				assert.ok(e instanceof DerivedError, `case ${id} bit ${bit}: ${String(e)}`);
			}
		}
		const trailing = new Uint8Array(frame.length + 1);
		trailing.set(frame);
		expect(() => decoder.decode(trailing, into, context)).toThrow(DerivedError);
	};
	for (let id = 0; id < 2400; id++) {
		const c = corpusCase(id);
		hostile(id, c.page, contextOf(c));
	}
	const base = random(9);
	for (let t = 0; t < 12; t++) {
		const moved = base.slice();
		moved.set(base.subarray(500 + t, 564 + t), 600 + 3 * t);
		moved.set(base.subarray(2000, 2100), 1500 + t);
		hostile(-1, moved, { parent: base });
		hostile(-2, chunked(base), { parent: base });
	}
	for (const member of ['xr', 'wr', 'dm', 'zref', 'shuffle'])
		assert.ok((seen[member] ?? 0) >= 12, member);
});

test('the encoder never emits an XR frame above 512 exceptions', () => {
	const cap = 512;
	for (const objective of ['bytes', 'fast'] as const) {
		for (let id = 0; id < 1200; id++) {
			const c = corpusCase(id);
			const frame = codec.encode(c.page, contextOf(c), { objective });
			if (frameMember(frame) !== 'xr') continue;
			const k = frame[3]! & 0x80 ? (frame[3]! & 127) | (frame[4]! << 7) : frame[3]!;
			assert.ok(k <= cap, `${objective} case ${id}: k ${k}`);
		}
	}
});
