import assert from 'node:assert/strict';
import { test } from 'vitest';
import {
	loadCheckpoint,
	memoryCheckpointStore,
	saveCheckpoint
} from '../../../src/memory/continuation.ts';
import { importMemory } from '../../../src/memory/import-memory.ts';
import { MemoryPool } from '../../../src/memory/reuse.ts';

const PAGE = 65536;
const limits = { initial: 2, maximum: 8 };

// a pool whose weak references the test can clear, as a full collection would
function pool() {
	const cleared = new Set<WebAssembly.Memory>();
	return {
		pool: new MemoryPool({
			weak: (memory) => ({ deref: () => (cleared.has(memory) ? undefined : memory) })
		}),
		collect: (memory: WebAssembly.Memory) => cleared.add(memory)
	};
}

test('with nothing kept a claim allocates the descriptor', () => {
	const claim = new MemoryPool().claim('a', limits);
	assert.equal(claim.reused, false);
	assert.equal(claim.memory.buffer.byteLength, 2 * PAGE);
	assert.equal(claim.startBytes, 2 * PAGE);
});

test('a kept memory comes back zeroed, grown to the initial size, and is not offered twice', () => {
	const { pool: p } = pool();
	const old = new WebAssembly.Memory({ initial: 1, maximum: 8 });
	new Uint8Array(old.buffer).fill(7);
	p.keep('a', old, { initial: 1, maximum: 8 });
	const claim = p.claim('a', limits);
	assert.equal(claim.reused, true);
	assert.equal(claim.memory, old);
	assert.equal(old.buffer.byteLength, 2 * PAGE);
	assert.ok(new Uint8Array(old.buffer).every((byte) => byte === 0));
	assert.equal(p.claim('a', limits).reused, false);
});

test('zero false leaves the bytes for a caller that restores an image over them', () => {
	const { pool: p } = pool();
	const old = new WebAssembly.Memory({ initial: 2, maximum: 8 });
	new Uint8Array(old.buffer)[100] = 9;
	p.keep('a', old);
	const claim = p.claim('a', limits, { zero: false });
	assert.equal(claim.reused, true);
	assert.equal(new Uint8Array(claim.memory.buffer)[100], 9);
});

test('a larger kept memory is taken by default and declined with acceptLarger false', () => {
	const { pool: p } = pool();
	const big = new WebAssembly.Memory({ initial: 4, maximum: 8 });
	p.keep('a', big, { initial: 4, maximum: 8 });
	const declined = p.claim('a', limits, { acceptLarger: false });
	assert.equal(declined.reused, false);
	assert.equal(declined.memory.buffer.byteLength, 2 * PAGE);
	assert.equal(p.bytes('a'), 4 * PAGE);
	const taken = p.claim('a', limits);
	assert.equal(taken.reused, true);
	assert.equal(taken.memory, big);
	assert.equal(taken.startBytes, 4 * PAGE);
});

test('a memory made with other limits is declined and stays kept', () => {
	const { pool: p } = pool();
	const claim = p.claim('a', { initial: 2, maximum: 16 });
	p.keep('a', claim.memory);
	assert.equal(p.claim('a', limits).reused, false);
	assert.equal(p.claim('a', { initial: 2, maximum: 16 }).reused, true);
});

test('a shared flag that differs declines the kept memory', () => {
	const { pool: p } = pool();
	const shared = new WebAssembly.Memory({ initial: 2, maximum: 8, shared: true });
	p.keep('a', shared);
	assert.equal(p.claim('a', limits).reused, false);
	const claim = p.claim('a', { ...limits, shared: true });
	assert.equal(claim.reused, true);
	assert.equal(claim.memory, shared);
});

test('a memory kept without limits trusts the caller on the maximum', () => {
	const { pool: p } = pool();
	const old = new WebAssembly.Memory({ initial: 2, maximum: 8 });
	p.keep('a', old);
	assert.equal(p.claim('a', limits).memory, old);
});

test('a memory the collector took is gone and the claim allocates', () => {
	const { pool: p, collect } = pool();
	const old = new WebAssembly.Memory({ initial: 2, maximum: 8 });
	p.keep('a', old);
	collect(old);
	assert.equal(p.bytes('a'), 0);
	const claim = p.claim('a', limits);
	assert.equal(claim.reused, false);
	assert.notEqual(claim.memory, old);
	assert.deepEqual(p.residency(), { memories: 0, bytes: 0 });
});

test('keys are independent and keep replaces what a key held', () => {
	const { pool: p } = pool();
	const a = new WebAssembly.Memory({ initial: 2, maximum: 8 });
	const b = new WebAssembly.Memory({ initial: 2, maximum: 8 });
	const c = new WebAssembly.Memory({ initial: 2, maximum: 8 });
	p.keep('a', a);
	p.keep('b', b);
	p.keep('a', c);
	assert.equal(p.claim('b', limits).memory, b);
	assert.equal(p.claim('a', limits).memory, c);
});

test('residency counts live kept memories and prunes the collected ones', () => {
	const { pool: p, collect } = pool();
	const a = new WebAssembly.Memory({ initial: 2, maximum: 8 });
	const b = new WebAssembly.Memory({ initial: 3, maximum: 8 });
	p.keep('a', a);
	p.keep('b', b);
	assert.deepEqual(p.residency(), { memories: 2, bytes: 5 * PAGE });
	collect(a);
	assert.deepEqual(p.residency(), { memories: 1, bytes: 3 * PAGE });
	p.forget('b');
	assert.deepEqual(p.residency(), { memories: 0, bytes: 0 });
});

test('keep prunes entries the collector took', () => {
	const { pool: p, collect } = pool();
	const a = new WebAssembly.Memory({ initial: 1, maximum: 8 });
	p.keep('a', a);
	collect(a);
	p.keep('b', new WebAssembly.Memory({ initial: 1, maximum: 8 }));
	assert.equal(p.residency().memories, 1);
});

test('grown measures from the claim, or from a baseline the caller took', () => {
	const claim = new MemoryPool().claim('a', limits);
	assert.equal(claim.grown(), 0);
	const booted = claim.memory.buffer.byteLength;
	claim.memory.grow(2);
	assert.equal(claim.grown(), 2 * PAGE);
	claim.memory.grow(1);
	assert.equal(claim.grown(booted), 3 * PAGE);
	assert.equal(claim.grown(claim.memory.buffer.byteLength), 0);
});

test('a reused memory reports growth from its large start, not its history', () => {
	const { pool: p } = pool();
	const old = new WebAssembly.Memory({ initial: 2, maximum: 8 });
	old.grow(4);
	p.keep('a', old);
	const claim = p.claim('a', limits);
	assert.equal(claim.startBytes, 6 * PAGE);
	assert.equal(claim.grown(), 0);
});

test('the default references keep a live memory across claims', () => {
	const p = new MemoryPool();
	const first = p.claim('a', limits);
	p.keep('a', first.memory);
	assert.equal(p.claim('a', limits).memory, first.memory);
});

test('a successor restores a checkpoint into its predecessor memory', () => {
	const { pool: p } = pool();
	const first = p.claim('machine', limits);
	const bytes = new Uint8Array(first.memory.buffer);
	for (let i = 0; i < PAGE; i += 4099) bytes[i] = (i % 251) + 1;
	const expected = bytes.slice();
	const store = memoryCheckpointStore();
	saveCheckpoint(store, first.memory, { state: 'x' });
	// bytes the predecessor wrote after its checkpoint, in the page the checkpoint holds as zeros
	bytes.fill(0xee, PAGE + 10, PAGE + 20);
	p.keep('machine', first.memory);
	const second = p.claim('machine', limits);
	assert.equal(second.reused, true);
	assert.equal(second.memory, first.memory);
	const restored = loadCheckpoint(store, second.memory);
	assert.equal(restored?.state, 'x');
	assert.deepEqual(new Uint8Array(second.memory.buffer), expected);
});

test('an imported-memory module instantiates twice into one allocation', () => {
	const section = (id: number, ...content: number[]) => [id, content.length, ...content];
	const source = Uint8Array.from([
		0x00,
		0x61,
		0x73,
		0x6d,
		0x01,
		0x00,
		0x00,
		0x00,
		...section(5, 1, 0x01, 2, 8),
		...section(7, 1, 6, ...Buffer.from('memory'), 0x02, 0x00),
		...section(11, 1, 0x00, 0x41, 0x04, 0x0b, 2, 5, 6)
	]);
	const module = new WebAssembly.Module(importMemory(source));
	const { pool: p } = pool();
	const first = p.claim('a', limits);
	const one = new WebAssembly.Instance(module, { env: { memory: first.memory } });
	assert.equal(one.exports.memory, first.memory);
	assert.deepEqual([...new Uint8Array(first.memory.buffer, 4, 2)], [5, 6]);
	new Uint8Array(first.memory.buffer)[4] = 99;
	p.keep('a', first.memory);
	const second = p.claim('a', limits);
	assert.equal(second.reused, true);
	const two = new WebAssembly.Instance(module, { env: { memory: second.memory } });
	assert.equal(two.exports.memory, first.memory);
	assert.deepEqual([...new Uint8Array(second.memory.buffer, 4, 2)], [5, 6]);
});

test('take returns undefined when nothing fits and allocates nothing', () => {
	const { pool: p, collect } = pool();
	assert.equal(p.take('a', limits), undefined);
	const big = new WebAssembly.Memory({ initial: 4, maximum: 8 });
	p.keep('a', big, { initial: 4, maximum: 8 });
	assert.equal(p.take('a', limits, { acceptLarger: false }), undefined);
	assert.equal(p.bytes('a'), 4 * PAGE);
	assert.equal(p.take('b', limits), undefined);
	const other = new WebAssembly.Memory({ initial: 2, maximum: 16 });
	p.keep('c', other, { initial: 2, maximum: 16 });
	assert.equal(p.take('c', limits), undefined);
	collect(big);
	assert.equal(p.take('a', limits), undefined);
	assert.equal(p.bytes('a'), 0);
});

test('take hands out a kept memory like claim, once, zeroed unless zero is false', () => {
	const { pool: p } = pool();
	const old = new WebAssembly.Memory({ initial: 1, maximum: 8 });
	new Uint8Array(old.buffer).fill(7);
	p.keep('a', old, { initial: 1, maximum: 8 });
	const taken = p.take('a', limits)!;
	assert.equal(taken.reused, true);
	assert.equal(taken.memory, old);
	assert.equal(old.buffer.byteLength, 2 * PAGE);
	assert.ok(new Uint8Array(old.buffer).every((byte) => byte === 0));
	assert.equal(p.take('a', limits), undefined);

	const again = new WebAssembly.Memory({ initial: 2, maximum: 8 });
	new Uint8Array(again.buffer)[5] = 9;
	p.keep('a', again);
	assert.equal(new Uint8Array(p.take('a', limits, { zero: false })!.memory.buffer)[5], 9);
});
