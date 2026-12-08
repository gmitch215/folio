import { expect, test } from 'vitest';
import {
	sqlSpill,
	swapPackedStore,
	swapPoolStore,
	swapTieredStore
} from '../../../../src/derived/swap/index.ts';
import {
	DerivedPageStore,
	PackedPageStore,
	RawPoolStore,
	SqlBlockSpill,
	TieredPageStore
} from '../../../../src/derived/swap/stores.ts';

const PAGE = 65536;
const SMALL = 4096;

// a page that depends on its number, with a stride so a codec has something to find
function page(seed: number, size = PAGE): Uint8Array {
	const out = new Uint8Array(size);
	const v = new DataView(out.buffer);
	for (let i = 0; i + 4 <= size; i += 8) {
		v.setUint32(i, (seed * 4096 + (i % 512)) >>> 0, true);
		v.setUint32(i + 4, i % 56 === 0 ? seed : 0, true);
	}
	return out;
}

function pageOfBytes(size: number, fill: number): Uint8Array {
	return new Uint8Array(size).fill(fill);
}

// the three statements SqlBlockSpill issues, over a Map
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

function readBack(store: { read(p: number, into: Uint8Array): void }, p: number, size: number) {
	const out = new Uint8Array(size);
	store.read(p, out);
	return out;
}

test('the raw pool keeps every page exact and counts all of it as resident', () => {
	const store = new RawPoolStore();
	store.write(3, page(3));
	store.write(9, page(9));
	store.write(3, page(33));
	expect(Buffer.from(readBack(store, 3, PAGE)).equals(Buffer.from(page(33)))).toBe(true);
	expect(store.storedBytes).toBe(2 * PAGE);
	expect(store.residentBytes).toBe(store.storedBytes);
	expect(store.peakResidentBytes).toBe(2 * PAGE);
	expect(() => store.read(7, new Uint8Array(PAGE))).toThrow('no stored page 7');
});

test('the derived pool keeps pages exact, compresses them and counts the chunks it holds', () => {
	const store = new DerivedPageStore();
	store.write(0, pageOfBytes(PAGE, 0));
	store.write(1, page(1));
	expect(Buffer.from(readBack(store, 0, PAGE)).equals(Buffer.from(pageOfBytes(PAGE, 0)))).toBe(
		true
	);
	expect(Buffer.from(readBack(store, 1, PAGE)).equals(Buffer.from(page(1)))).toBe(true);
	expect(store.storedBytes).toBeLessThan(PAGE);
	expect(store.residentBytes).toBe(store.storedBytes);
	expect(store.peakResidentBytes).toBe(store.peakBytes);
	expect(() => store.read(5, new Uint8Array(PAGE))).toThrow('no stored page 5');
});

test('the tiered store spills past its pool and keeps the pool as its resident bytes', () => {
	const sql = memorySql();
	const spill = sqlSpill(sql);
	const store = new TieredPageStore(spill, { poolBytes: 3 * 1024 });
	for (let p = 0; p < 12; p++) store.write(p, page(p));
	expect(store.spillWrites).toBeGreaterThan(0);
	expect(spill.get(0)).toBeDefined();
	expect(Buffer.from(readBack(store, 0, PAGE)).equals(Buffer.from(page(0)))).toBe(true);
	expect(store.spillReads).toBeGreaterThan(0);
	expect(store.residentBytes).toBeLessThanOrEqual(3 * 1024);
	expect(store.residentBytes).toBe(store.storedBytes);
	expect(store.spilledBytes).toBeGreaterThan(0);
	let spilled = 0;
	for (let p = 0; p < 12; p++) spilled += spill.get(p)?.length ?? 0;
	expect(store.spilledBytes).toBe(spilled);
	expect(() => store.read(99, new Uint8Array(PAGE))).toThrow('no stored page 99');
});

test('a re-read of a pooled page is a pool hit, not a spill read', () => {
	const store = new TieredPageStore(new SqlBlockSpill(memorySql()), { poolBytes: 1 << 20 });
	store.write(4, page(4));
	const before = store.spillReads;
	readBack(store, 4, PAGE);
	expect(store.poolHits).toBe(1);
	expect(store.spillReads).toBe(before);
});

test('the SQL spill stores one row a page and returns the block bytes', () => {
	const sql = memorySql();
	const spill = new SqlBlockSpill(sql);
	spill.put(2, Uint8Array.of(1, 2, 3));
	spill.put(2, Uint8Array.of(4, 5));
	expect(spill.rows).toBe(1);
	expect(Array.from(spill.get(2)!)).toEqual([4, 5]);
	expect(spill.get(8)).toBeUndefined();
	expect(sql.rows.size).toBe(1);
});

test('the packed store keeps 4 KiB pages exact, stores no slab bytes for zero, refuses size', () => {
	const store = new PackedPageStore();
	store.write(5, page(5, SMALL));
	store.write(6, pageOfBytes(SMALL, 0));
	expect(Buffer.from(readBack(store, 5, SMALL)).equals(Buffer.from(page(5, SMALL)))).toBe(true);
	expect(readBack(store, 6, SMALL).every((b) => b === 0)).toBe(true);
	expect(store.liveBytes).toBeGreaterThan(0);
	expect(store.residentBytes).toBe(store.storedBytes);
	expect(() => store.write(0, new Uint8Array(PAGE))).toThrow('pages are 4096 bytes');
	expect(() => store.read(40000, new Uint8Array(SMALL))).toThrow('no stored page 40000');
});

test('a compaction leaves every live page exact and clears the dead space', () => {
	const store = new PackedPageStore({ minDead: 1024, deadRatio: 0 });
	for (let round = 0; round < 6; round++)
		for (let p = 0; p < 8; p++) store.write(p, page(p * 10 + round, SMALL));
	expect(store.compactions).toBeGreaterThan(0);
	for (let p = 0; p < 8; p++)
		expect(
			Buffer.from(readBack(store, p, SMALL)).equals(Buffer.from(page(p * 10 + 5, SMALL)))
		).toBe(true);
});

test('the swap factories return stores that report resident bytes', () => {
	const pool = swapPoolStore();
	pool.write(1, page(1));
	expect(pool.residentBytes).toBe(pool.storedBytes);
	const raw = swapPoolStore({ mode: 'raw' });
	expect(raw).toBeInstanceOf(RawPoolStore);
	expect(swapPoolStore()).toBeInstanceOf(DerivedPageStore);
	expect(swapTieredStore({ poolBytes: 1 << 20, spill: sqlSpill(memorySql()) })).toBeInstanceOf(
		TieredPageStore
	);
	expect(swapPackedStore()).toBeInstanceOf(PackedPageStore);
});
