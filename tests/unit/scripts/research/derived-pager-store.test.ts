import { expect, test } from 'vitest';
import { DerivedPageStore } from '../../../../scripts/research/derived-pager-store.ts';
import {
	LogicalHeap,
	Pager,
	physicalPagesFor,
	type Layout
} from '../../../../scripts/research/elastic-pager.ts';

const PAGE = 65536;
const layout: Layout = {
	tableBase: 4 * PAGE,
	identity: [[0, 5]],
	heapStart: 16,
	frameRuns: [
		[5, 9],
		[12, Infinity]
	]
};
const HEAP = 16 * PAGE;

function make(frames: number, store: DerivedPageStore, logicalPages: number) {
	const memory = new WebAssembly.Memory({ initial: physicalPagesFor(layout, frames) });
	const pager = new Pager({ memory, layout, frames, store, logicalBytes: logicalPages * PAGE });
	return { pager, heap: new LogicalHeap(pager) };
}

// words that repeat with a stride, the shape of allocator-tidy heap pages
function content(page: number): Uint8Array {
	const out = new Uint8Array(PAGE);
	const v = new DataView(out.buffer);
	for (let i = 0; i < PAGE / 8; i++) {
		v.setUint32(i * 8, (page * 4096 + (i % 64) * 16) >>> 0, true);
		v.setUint32(i * 8 + 4, i % 7 === 0 ? page : 0, true);
	}
	return out;
}

test('a heap larger than its frames comes back exact from derived blocks', () => {
	const store = new DerivedPageStore();
	const { heap, pager } = make(4, store, 56);
	for (let p = 0; p < 40; p++) heap.write(HEAP + p * PAGE, content(p));
	for (let pass = 0; pass < 2; pass++)
		for (let p = 39; p >= 0; p--)
			expect(Buffer.from(heap.read(HEAP + p * PAGE, PAGE))).toEqual(Buffer.from(content(p)));
	expect(pager.stats.hard).toBeGreaterThan(0);
	expect(store.storedBytes).toBeGreaterThan(0);
	expect(store.storedBytes).toBeLessThan(36 * PAGE);
	expect(store.peakBytes).toBeGreaterThanOrEqual(store.storedBytes);
});

test('a page that was never written is not in the store', () => {
	const store = new DerivedPageStore();
	expect(() => store.read(3, new Uint8Array(PAGE))).toThrow('no stored page');
});
