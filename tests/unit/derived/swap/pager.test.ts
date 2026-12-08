import { crc32 as zlibCrc } from 'node:zlib';
import { expect, test } from 'vitest';
import {
	sqlSpill,
	swapPackedStore,
	swapPoolStore,
	swapTieredStore,
	type SwapStore
} from '../../../../src/derived/swap/index.ts';
import {
	crc32,
	LogicalHeap,
	Pager,
	physicalPagesFor,
	type Layout,
	type PageStore
} from '../../../../src/derived/swap/pager.ts';
import type { PagedGuest } from '../../../../src/memory/paged-continuation.ts';

const PAGE = 65536;
// the table takes physical pages 4 to 7, frames sit at 8 to 11 and past 20; nothing overlaps
const layout: Layout = {
	tableBase: 4 * PAGE,
	identity: [[0, 4]],
	heapStart: 16,
	frameRuns: [
		[8, 12],
		[20, Infinity]
	]
};
const HEAP = 16 * PAGE;

function make(frames: number, store: PageStore, logicalPages: number) {
	const memory = new WebAssembly.Memory({ initial: physicalPagesFor(layout, frames) });
	const pager = new Pager({
		memory,
		layout,
		frames,
		store,
		logicalBytes: (16 + logicalPages) * PAGE
	});
	return { pager, heap: new LogicalHeap(pager), memory };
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

// a stand-in for a Durable Object's sql that answers the three statements SqlBlockSpill issues
function memorySql() {
	const rows = new Map<unknown, unknown>();
	return {
		rows,
		exec(query: string, ...bindings: unknown[]) {
			if (/^SELECT/i.test(query)) {
				const value = rows.get(bindings[0]);
				return { toArray: () => (value === undefined ? [] : [{ value }]) };
			}
			if (/^INSERT/i.test(query)) rows.set(bindings[0], bindings[1]);
			return { toArray: () => [] };
		}
	};
}

test('crc32 equals node:zlib on every length class, offset and seed', () => {
	const big = new Uint8Array(70000);
	for (let i = 0; i < big.length; i++) big[i] = (i * 2654435761) >>> 24;
	const lengths = [0, 1, 2, 3, 4, 5, 7, 8, 9, 63, 64, 65, 4095, 4096, 4097, 65535, 65536, 65537];
	for (const n of lengths) {
		const view = big.subarray(13, 13 + n);
		expect(crc32(view)).toBe(zlibCrc(view));
		expect(crc32(view, 0xdeadbeef)).toBe(zlibCrc(view, 0xdeadbeef));
	}
	expect(crc32(new Uint8Array(PAGE))).toBe(zlibCrc(new Uint8Array(PAGE)));
	expect(crc32(new Uint8Array(PAGE).fill(0xff))).toBe(zlibCrc(new Uint8Array(PAGE).fill(0xff)));
});

test('crc32 equals node:zlib on every length to 300 at every alignment', () => {
	const src = big(320, 5);
	for (let off = 0; off < 8; off++) {
		for (let n = 0; n <= 300; n++) {
			const view = src.subarray(off, off + n);
			expect(crc32(view)).toBe(zlibCrc(view));
		}
	}
});

test('crc32 continues an earlier call the way node:zlib does', () => {
	const a = big(300, 1);
	const b = big(777, 2);
	const whole = new Uint8Array([...a, ...b]);
	expect(crc32(b, crc32(a))).toBe(crc32(whole));
	expect(crc32(b, crc32(a))).toBe(zlibCrc(b, zlibCrc(a)));
});

function big(n: number, seed: number) {
	const out = new Uint8Array(n);
	for (let i = 0; i < n; i++) out[i] = (i * 131 + seed * 17) & 255;
	return out;
}

test('a pager is a PagedGuest and reports its identity ranges without the table', () => {
	const guest: PagedGuest = make(4, swapPoolStore(), 40).pager;
	expect(guest.identityRanges).toEqual([[0, 4]]);
});

test('residency lists the frame, table and identity terms and the resident frame count', () => {
	const { pager, heap } = make(4, swapPoolStore(), 40);
	expect(pager.residency()).toEqual({
		frames: 4,
		residentFrames: 0,
		frameBytes: 4 * PAGE,
		tableBytes: 4 * PAGE,
		identityBytes: 4 * PAGE
	});
	heap.write(HEAP, content(0));
	heap.write(HEAP + PAGE, content(1));
	expect(pager.residency().residentFrames).toBe(2);
	expect(pager.residency().frameBytes).toBe(4 * PAGE);
});

for (const [name, build] of [
	['raw pool', () => swapPoolStore({ mode: 'raw' })],
	['zstd pool', () => swapPoolStore({ mode: 'zstd' })],
	['derived pool', () => swapPoolStore({ mode: 'derived' })],
	[
		'tiered store with SQL rows',
		() => swapTieredStore({ poolBytes: 3 * 1024, spill: sqlSpill(memorySql()) })
	]
] as const) {
	test(`a heap larger than its frames comes back exact through the ${name}`, () => {
		const store: SwapStore = build();
		const { heap, pager } = make(4, store, 40);
		for (let p = 0; p < 40; p++) heap.write(HEAP + p * PAGE, content(p));
		for (let pass = 0; pass < 2; pass++)
			for (let p = 39; p >= 0; p--) {
				const got = Buffer.from(heap.read(HEAP + p * PAGE, PAGE));
				expect(got.equals(Buffer.from(content(p)))).toBe(true);
			}
		expect(pager.stats.hard).toBeGreaterThan(0);
		expect(store.residentBytes).toBe(store.storedBytes);
		expect(store.peakResidentBytes).toBeGreaterThanOrEqual(store.residentBytes);
	});
}

test('a packed store refuses pages that are not its page size', () => {
	const store = swapPackedStore();
	expect(store.residentBytes).toBe(store.storedBytes);
	expect(() => store.write(0, new Uint8Array(PAGE))).toThrow('pages are 4096 bytes');
});

// adopt: a clean pager over a memory of 40 pages; frames sit at 8 to 11, then from 20
function fresh(extra: Partial<Layout> = {}, frames = 6, memoryPages = 40) {
	const memory = new WebAssembly.Memory({ initial: memoryPages });
	const held = new Map<number, Uint8Array>();
	const store: PageStore = {
		get storedBytes() {
			return held.size * PAGE;
		},
		read: (page, into) => into.set(held.get(page)!),
		write: (page, bytes) => void held.set(page, bytes.slice())
	};
	const pager = new Pager({
		memory,
		layout: { ...layout, ...extra },
		frames,
		store,
		logicalBytes: memoryPages * PAGE
	});
	return { pager, memory, store, held };
}

test('adopt maps pages in place and marks them dirty', () => {
	const { pager, memory, held } = fresh();
	const bytes = new Uint8Array(memory.buffer);
	bytes[20 * PAGE + 5] = 7;
	bytes[21 * PAGE + 9] = 9;
	// six frames: 8 to 11, 20, 21; a range over 20 to 22 adopts both in place
	pager.adopt(20, 22);
	expect(pager.isResident(20)).toBe(true);
	expect(pager.isResident(21)).toBe(true);
	expect(pager.residentFrames()).toBe(2);
	expect(pager.stats.writebacks).toBe(0);
	pager.flush();
	expect(pager.stats.writebacks).toBe(2);
	expect(held.get(20)![5]).toBe(7);
	expect(held.get(21)![9]).toBe(9);
});

test('adopt writes a page with no frame at its address to the store', () => {
	const { pager, memory, held } = fresh(
		{
			frameRuns: [
				[8, 12],
				[20, 40]
			]
		},
		5
	);
	new Uint8Array(memory.buffer)[23 * PAGE + 1] = 5;
	// five frames: 8 to 11 and 20; pages 21 to 23 have none
	pager.adopt(20, 24);
	expect(pager.isResident(20)).toBe(true);
	expect(pager.isResident(23)).toBe(false);
	expect(held.get(23)![1]).toBe(5);
	expect(pager.stats.writebacks).toBe(3);
});

test('adopt names each precondition it refuses', () => {
	expect(() => fresh().pager.adopt(22, 20)).toThrow('is not 0 <= first <= brk');
	expect(() => fresh().pager.adopt(1.5, 3)).toThrow('is not 0 <= first <= brk');
	expect(() => fresh().pager.adopt(8, 10)).toThrow('below heapStart 16');
	expect(() =>
		fresh({
			identity: [
				[0, 4],
				[24, 26]
			],
			frameRuns: [[20, 40]]
		}).pager.adopt(23, 25)
	).toThrow('page 24 is in the identity region');
	expect(() => fresh().pager.adopt(18, 20)).toThrow('page 18 is outside the frame runs');
	const taken = fresh();
	taken.pager.adopt(20, 21);
	expect(() => taken.pager.adopt(21, 22)).toThrow('already holds resident pages');
	// a pager that has faulted holds a frame too
	const faulted = fresh();
	faulted.pager.base(30);
	expect(() => faulted.pager.adopt(20, 21)).toThrow('already holds resident pages');
});

test('adopt refuses memory smaller than the range and a store that rejects a page', () => {
	const tiny = fresh(
		{
			frameRuns: [
				[8, 12],
				[20, 40]
			]
		},
		5,
		30
	);
	expect(() => tiny.pager.adopt(24, 32)).toThrow('memory is smaller than 32 pages');

	const rejecting = fresh(
		{
			frameRuns: [
				[8, 12],
				[20, 40]
			]
		},
		5
	);
	const original = rejecting.store.write;
	rejecting.store.write = () => {
		throw new Error('disk full');
	};
	expect(() => rejecting.pager.adopt(21, 23)).toThrow('the store rejected page 21');
	// nothing changed: no frame was taken and no page marked stored
	expect(rejecting.pager.residentFrames()).toBe(0);
	rejecting.store.write = original;
	rejecting.pager.adopt(21, 23);
	expect(rejecting.pager.stats.writebacks).toBe(2);
});
