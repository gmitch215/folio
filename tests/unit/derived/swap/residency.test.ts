import { expect, test } from 'vitest';
import { Pager, physicalPagesFor, type Layout } from '../../../../src/derived/swap/pager.ts';
import { swapResidency } from '../../../../src/derived/swap/residency.ts';
import { swapPoolStore } from '../../../../src/derived/swap/stores.ts';

const PAGE = 65536;
const layout: Layout = {
	tableBase: 4 * PAGE,
	identity: [[0, 4]],
	heapStart: 16,
	frameRuns: [
		[8, 12],
		[20, Infinity]
	]
};
// the translation table takes pages 4 to 7 and the write table pages 8 to 11, frames sit at 12 to 15
const writing: Layout = {
	tableBase: 4 * PAGE,
	writeTableBase: 8 * PAGE,
	identity: [[0, 4]],
	heapStart: 16,
	frameRuns: [[12, 16]]
};

function pagerOver(l: Layout, frames: number) {
	const memory = new WebAssembly.Memory({ initial: physicalPagesFor(l, frames) });
	const store = swapPoolStore({ mode: 'raw' });
	const pager = new Pager({ memory, layout: l, frames, store, logicalBytes: 20 * PAGE });
	return { memory, pager, store };
}

test('residency lists each term by hand: frames, table, identity, store and extras', () => {
	const { memory, pager, store } = pagerOver(layout, 4);
	store.write(16, new Uint8Array(PAGE));
	store.write(17, new Uint8Array(PAGE));
	const residency = swapResidency({
		memory,
		pager,
		stores: [store],
		extras: { sessions: 1000, queue: 24 }
	});
	expect(residency.frames).toBe(4 * PAGE);
	expect(residency.translationTable).toBe(4 * PAGE);
	expect(residency.writeTable).toBe(0);
	expect(residency.identityPages).toBe(4 * PAGE);
	expect(residency.stores).toBe(2 * PAGE);
	expect(residency.extras).toEqual({ sessions: 1000, queue: 24 });
	expect(residency.total).toBe(4 * PAGE + 4 * PAGE + 4 * PAGE + 2 * PAGE + 1024);
	expect(residency.linearMemoryBytes).toBe(memory.buffer.byteLength);
});

test('a layout with a write table splits the pager table into two terms', () => {
	const { pager } = pagerOver(writing, 4);
	const residency = swapResidency({ pager });
	expect(residency.translationTable).toBe(4 * PAGE);
	expect(residency.writeTable).toBe(4 * PAGE);
	expect(residency.total).toBe(4 * PAGE + 4 * PAGE + 4 * PAGE + 4 * PAGE);
});

test('the total is the sum of the terms and notCounted is present and non-empty', () => {
	const residency = swapResidency({ frameBytes: 3 * PAGE, stores: [{ residentBytes: 77 }] });
	expect(residency.total).toBe(3 * PAGE + 77);
	expect(residency.frames).toBe(3 * PAGE);
	expect(residency.linearMemoryBytes).toBe(0);
	expect(residency.notCounted.length).toBeGreaterThan(0);
	expect(residency.notCounted.every((s) => s.length > 0)).toBe(true);
});

test('an empty call counts nothing and still reports what it leaves out', () => {
	const residency = swapResidency({});
	expect(residency.total).toBe(0);
	expect(residency.notCounted.length).toBeGreaterThan(0);
});
