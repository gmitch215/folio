import assert from 'node:assert/strict';
import { expect, test } from 'vitest';
import { DerivedError } from '../../../src/derived/codec.ts';
import {
	applyExtent,
	lowerMemoryMinimum,
	planExtent,
	type DlmallocFacts
} from '../../../src/derived/extent.ts';
import { moduleImage } from '../../../src/derived/module-image.ts';

const PAGE = 65536;

const facts: DlmallocFacts = {
	mstate: 0x1000,
	offTop: 12,
	offTopsize: 8,
	offSeg: 440,
	offFootprint: 432,
	sizeofMstate: 480,
	heapBase: 0x2000,
	brk: 4 * PAGE,
	dataEnd: 0x1000,
	stackHigh: 0x800
};

// a heap whose top chunk starts at `top`, with the state dlmalloc keeps
function heap(top: number, pages = 4): Uint8Array {
	const memory = new Uint8Array(pages * PAGE);
	const v = new DataView(memory.buffer);
	const brk = pages * PAGE;
	const topsize = brk - 40 - top;
	v.setUint32(facts.mstate + facts.offTop, top, true);
	v.setUint32(facts.mstate + facts.offTopsize, topsize, true);
	v.setUint32(facts.mstate + facts.offSeg, facts.heapBase, true);
	v.setUint32(facts.mstate + facts.offSeg + 4, brk - facts.heapBase, true);
	v.setUint32(facts.mstate + 432, brk - facts.heapBase, true);
	v.setUint32(top + 4, topsize | 1, true);
	v.setUint32(brk - 36, 40, true);
	memory.fill(0xab, 0x3000, 0x3100);
	return memory;
}

const at = (pages: number): DlmallocFacts => ({ ...facts, brk: pages * PAGE });

test('a heap with a small top chunk can restore into one page', () => {
	const memory = heap(0x5000);
	const plan = planExtent(memory, facts);
	assert.equal(plan.targetPages, 1);
	assert.equal(plan.reduction, 3 * PAGE);
	assert.ok(Object.values(plan.checks).every(Boolean));
	const out = applyExtent(memory, plan);
	assert.equal(out.length, PAGE);
	const v = new DataView(out.buffer);
	const topsize = PAGE - 40 - 0x5000;
	assert.equal(v.getUint32(facts.mstate + facts.offTopsize, true), topsize);
	assert.equal(v.getUint32(0x5004, true), topsize | 1);
	assert.equal(v.getUint32(facts.mstate + 432, true), PAGE - facts.heapBase);
	assert.equal(v.getUint32(facts.mstate + facts.offSeg + 4, true), PAGE - facts.heapBase);
	assert.equal(v.getUint32(PAGE - 36, true), 40);
	assert.equal(out[0x3000], 0xab);
	assert.ok(out.subarray(PAGE - 40, PAGE - 36).every((b) => b === 0));
});

test('the target keeps the top chunk and its fencepost', () => {
	const memory = heap(PAGE + 0x100);
	const plan = planExtent(memory, facts);
	assert.equal(plan.targetPages, 2);
	assert.ok(plan.targetBytes >= PAGE + 0x100 + 40 + 16);
});

test('a heap that cannot shrink restores as a plain copy', () => {
	const memory = heap(4 * PAGE - 100);
	const plan = planExtent(memory, facts);
	assert.equal(plan.reduction, 0);
	assert.equal(plan.patches.length, 0);
	assert.deepEqual(applyExtent(memory, plan), memory);
});

test('the sbrk word is patched when the module has one in memory', () => {
	const memory = heap(0x5000);
	new DataView(memory.buffer).setUint32(0x900, 4 * PAGE, true);
	const plan = planExtent(memory, { ...facts, sbrkAddress: 0x900 });
	const out = applyExtent(memory, plan);
	assert.equal(new DataView(out.buffer).getUint32(0x900, true), PAGE);
	assert.equal(plan.patches.at(-1)!.field, 'sbrk');
});

test('allocator state that does not match the facts is refused', () => {
	const memory = heap(0x5000);
	new DataView(memory.buffer).setUint32(0x5004, 7, true);
	expect(() => planExtent(memory, facts)).toThrow(DerivedError);
	const other = heap(0x5000, 2);
	expect(() => planExtent(other, facts)).toThrow(DerivedError);
	expect(() => planExtent(heap(0x5000, 2), at(2))).not.toThrow();
	expect(() => planExtent(new Uint8Array(100), facts)).toThrow(DerivedError);
});

test('a plan only applies to the memory it was made from', () => {
	const memory = heap(0x5000);
	const plan = planExtent(memory, facts);
	expect(() => applyExtent(new Uint8Array(PAGE), plan)).toThrow(DerivedError);
});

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
const section = (id: number, body: number[]) => [id, ...leb(body.length), ...body];
const str = (s: string) => [s.length, ...new TextEncoder().encode(s)];
const header = [0, 0x61, 0x73, 0x6d, 1, 0, 0, 0];

test('lowering an imported memory minimum keeps the file the same length', () => {
	const imports = [1, ...str('env'), ...str('memory'), 2, 1, ...leb(1024), ...leb(2048)];
	const wasm = Uint8Array.from([...header, ...section(2, imports)]);
	const lowered = lowerMemoryMinimum(wasm, 1);
	assert.equal(lowered.length, wasm.length);
	assert.equal(moduleImage(lowered).initialPages, 1);
	assert.equal(moduleImage(wasm).initialPages, 1024);
	const bytes = [...lowered.subarray(lowered.length - 4)];
	assert.deepEqual(bytes, [0x81, 0x00, ...leb(2048).slice(0, 2)]);
});

test('lowering a defined memory works and raising is refused', () => {
	const wasm = Uint8Array.from([...header, ...section(5, [1, 0, ...leb(200)])]);
	assert.equal(moduleImage(lowerMemoryMinimum(wasm, 20)).initialPages, 20);
	expect(() => lowerMemoryMinimum(wasm, 300)).toThrow(DerivedError);
	expect(() => lowerMemoryMinimum(wasm, -1)).toThrow(RangeError);
	expect(() => lowerMemoryMinimum(Uint8Array.from(header), 1)).toThrow(DerivedError);
});

test('an import list with other kinds before the memory is walked correctly', () => {
	const imports = [
		3,
		...str('env'),
		...str('f'),
		0,
		0,
		...str('env'),
		...str('t'),
		1,
		0x70,
		0,
		...leb(10),
		...str('env'),
		...str('memory'),
		2,
		0,
		...leb(500)
	];
	const wasm = Uint8Array.from([...header, ...section(2, imports)]);
	assert.equal(moduleImage(lowerMemoryMinimum(wasm, 3)).initialPages, 3);
});

test('memory trimmed to the break is refused, because the plan needs the whole live memory', () => {
	const memory = heap(0x5000);
	const trimmed = memory.subarray(0, 3 * PAGE + 1234);
	try {
		planExtent(trimmed, facts);
		assert.fail('planned over a trimmed memory');
	} catch (e) {
		assert.equal((e as DerivedError).code, 'extent');
	}
	expect(() => planExtent(new Uint8Array(0), facts)).toThrow(DerivedError);
});
