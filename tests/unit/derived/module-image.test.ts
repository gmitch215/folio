import assert from 'node:assert/strict';
import { expect, test } from 'vitest';
import { DerivedError } from '../../../src/derived/codec.ts';
import { moduleImage } from '../../../src/derived/module-image.ts';

const leb = (n: number): number[] => {
	const out: number[] = [];
	do {
		let b = n & 0x7f;
		n >>>= 7;
		if (n) b |= 0x80;
		out.push(b);
	} while (n);
	return out;
};
const sleb = (n: number): number[] => {
	const out: number[] = [];
	for (;;) {
		const b = n & 0x7f;
		n >>= 7;
		if ((n === 0 && (b & 0x40) === 0) || (n === -1 && (b & 0x40) !== 0)) {
			out.push(b);
			return out;
		}
		out.push(b | 0x80);
	}
};
const section = (id: number, body: number[]) => [id, ...leb(body.length), ...body];
const str = (s: string) => [...leb(s.length), ...new TextEncoder().encode(s)];
const header = [0, 0x61, 0x73, 0x6d, 1, 0, 0, 0];
const segment = (at: number, bytes: number[]) => [
	0,
	0x41,
	...sleb(at),
	0x0b,
	...leb(bytes.length),
	...bytes
];

test('active segments are laid out at their offsets', () => {
	const wasm = Uint8Array.from([
		...header,
		...section(5, [1, 0, 2]),
		...section(11, [...leb(2), ...segment(8, [1, 2, 3]), ...segment(20, [9])])
	]);
	const m = moduleImage(wasm);
	assert.equal(m.initialPages, 2);
	assert.equal(m.segments, 2);
	assert.equal(m.image.length, 21);
	assert.deepEqual([...m.image.subarray(8, 11)], [1, 2, 3]);
	assert.equal(m.image[20], 9);
	assert.equal(m.image[0], 0);
});

test('an imported memory sets the initial size', () => {
	const imports = [1, ...str('env'), ...str('memory'), 2, 1, ...leb(1024), ...leb(2048)];
	const wasm = Uint8Array.from([
		...header,
		...section(2, imports),
		...section(11, [...leb(1), ...segment(1024, [7, 7])])
	]);
	const m = moduleImage(wasm);
	assert.equal(m.initialPages, 1024);
	assert.equal(m.image.length, 1026);
});

test('passive segments are skipped and a module without data has an empty image', () => {
	const passive = [1, 2, 5, 6];
	const wasm = Uint8Array.from([...header, ...section(11, [...leb(1), ...passive])]);
	assert.equal(moduleImage(wasm).image.length, 0);
	assert.equal(moduleImage(Uint8Array.from(header)).initialPages, 0);
});

test('large offsets decode as unsigned', () => {
	const wasm = Uint8Array.from([
		...header,
		...section(5, [1, 0, 200]),
		...section(11, [...leb(1), ...segment(70000, [5])])
	]);
	assert.equal(moduleImage(wasm).image.length, 70001);
});

test('unsupported or damaged modules throw a typed error', () => {
	const global = [0, 0x23, 0, 0x0b, 1, 7];
	const bad = Uint8Array.from([...header, ...section(11, [...leb(1), ...global])]);
	expect(() => moduleImage(bad)).toThrow(DerivedError);
	expect(() => moduleImage(Uint8Array.of(1, 2, 3, 4, 5, 6, 7, 8))).toThrow(DerivedError);
	expect(() => moduleImage(Uint8Array.from([...header, 11, 50, 1]))).toThrow(DerivedError);
	const past = Uint8Array.from([
		...header,
		...section(5, [1, 0, 1]),
		...section(11, [...leb(1), ...segment(70000, [5])])
	]);
	expect(() => moduleImage(past)).toThrow(DerivedError);
});

test('an imported memory with a minimum below its segments is accepted, a defined one is not', () => {
	const imports = [1, ...str('env'), ...str('memory'), 2, 0, ...leb(1)];
	const wasm = Uint8Array.from([
		...header,
		...section(2, imports),
		...section(11, [...leb(1), ...segment(70000, [5])])
	]);
	assert.equal(moduleImage(wasm).initialPages, 1);
	assert.equal(moduleImage(wasm).image.length, 70001);
});
