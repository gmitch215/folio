import { expect, test } from 'vitest';
import {
	sqlSpill,
	swapDeltaStore,
	swapPackedStore,
	swapPoolStore,
	swapTieredStore,
	type BlockSpill
} from '../../../../src/derived/swap/index.ts';
import {
	DeltaPageStore,
	DerivedPageStore,
	PackedPageStore,
	RawPoolStore,
	SpillBudgetSpent,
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

// rows in a Map, the shape a Durable Object's reference rows take
function mapRows(): BlockSpill & { rows: Map<number, Uint8Array> } {
	const rows = new Map<number, Uint8Array>();
	return {
		rows,
		get: (p) => rows.get(p),
		put: (p, block) => void rows.set(p, block.slice())
	};
}

// bytes from a seeded generator, so every 64-byte block differs from its neighbours
function noise(seed: number, size = PAGE): Uint8Array {
	const out = new Uint8Array(size);
	let x = seed * 2654435761 + 1;
	for (let i = 0; i < size; i++) {
		x ^= x << 13;
		x ^= x >>> 17;
		x ^= x << 5;
		out[i] = x & 0xff;
	}
	return out;
}

function sameBytes(a: Uint8Array, b: Uint8Array) {
	return Buffer.from(a).equals(Buffer.from(b));
}

test('a delta page equal to its reference keeps no blocks and reads back exact', () => {
	const base = page(1);
	const store = swapDeltaStore({
		rows: mapRows(),
		beneath: new RawPoolStore(),
		budgetBytes: 1 << 20,
		seed: 7
	});
	store.captureReference(1, base);
	store.write(1, base);
	expect(store.stats.unchanged).toBe(1);
	expect(store.stats.kept).toBe(0);
	expect(sameBytes(readBack(store, 1, PAGE), base)).toBe(true);
});

test('a delta page that changed in one block keeps that block and reads back exact', () => {
	const base = page(2);
	const store = swapDeltaStore({
		rows: mapRows(),
		beneath: new RawPoolStore(),
		budgetBytes: 1 << 20,
		seed: 7
	});
	store.captureReference(2, base);
	const next = base.slice();
	next[100] = (next[100]! + 1) & 0xff;
	store.write(2, next);
	expect(store.stats.kept).toBe(1);
	expect(store.stats.changedBlocks).toBe(1);
	expect(sameBytes(readBack(store, 2, PAGE), next)).toBe(true);
});

test('a delta page changed in every block spills whole past the budget and reads back exact', () => {
	const base = noise(3);
	const beneath = new RawPoolStore();
	const store = swapDeltaStore({ rows: mapRows(), beneath, budgetBytes: 1000, seed: 7 });
	store.captureReference(3, base);
	const next = noise(4);
	store.write(3, next);
	expect(store.stats.spilled).toBe(1);
	expect(store.spillWrites).toBe(2);
	expect(sameBytes(readBack(store, 3, PAGE), next)).toBe(true);
	expect(beneath.storedBytes).toBe(PAGE);
});

test('a delta page with no reference keeps its non-zero blocks and reads back exact', () => {
	const store = swapDeltaStore({
		rows: mapRows(),
		beneath: new RawPoolStore(),
		budgetBytes: 1 << 20
	});
	const zero = new Uint8Array(PAGE);
	const one = new Uint8Array(PAGE);
	one[PAGE - 1] = 9;
	store.write(0, zero);
	store.write(1, one);
	expect(store.stats.unchanged).toBe(1);
	expect(store.stats.changedBlocks).toBe(1);
	expect(sameBytes(readBack(store, 0, PAGE), zero)).toBe(true);
	expect(sameBytes(readBack(store, 1, PAGE), one)).toBe(true);
});

test('the reference hashes count in the isolate and a reference row is written once', () => {
	const rows = mapRows();
	const store = swapDeltaStore({
		rows,
		beneath: new RawPoolStore(),
		budgetBytes: 1 << 20,
		seed: 7
	});
	const base = page(5);
	store.captureReference(5, base);
	store.captureReference(5, base);
	expect(store.stats.referenceCaptures).toBe(1);
	expect(rows.rows.size).toBe(1);
	// two 32-bit words per 64-byte block, 1024 blocks a 64 KiB page
	expect(store.residentBytes).toBe((PAGE / 64) * 8);
	expect(() => store.captureReference(5, page(6))).toThrow('differs from the captured one');
});

test('a reference refuses a page already written without one', () => {
	const store = swapDeltaStore({
		rows: mapRows(),
		beneath: new RawPoolStore(),
		budgetBytes: 1 << 20
	});
	store.write(6, page(6));
	expect(() => store.captureReference(6, page(6))).toThrow('written before its reference');
});

test('a delta read whose reference row has gone is refused', () => {
	const rows = mapRows();
	const store = swapDeltaStore({
		rows,
		beneath: new RawPoolStore(),
		budgetBytes: 1 << 20,
		seed: 7
	});
	store.captureReference(8, page(8));
	rows.rows.delete(8);
	expect(() => readBack(store, 8, PAGE)).toThrow('reference row for page 8 is gone');
});

test('a delta page of a size that is not whole blocks is refused, and an unknown page is too', () => {
	const store = swapDeltaStore({
		rows: mapRows(),
		beneath: new RawPoolStore(),
		budgetBytes: 1 << 20
	});
	expect(() => store.write(0, new Uint8Array(100))).toThrow('not whole 64-byte blocks');
	expect(() => readBack(store, 77, PAGE)).toThrow('no stored page 77');
});

test('each delta store draws its own seed unless one is given', () => {
	const a = swapDeltaStore({ rows: mapRows(), beneath: new RawPoolStore(), budgetBytes: 1 });
	const b = swapDeltaStore({ rows: mapRows(), beneath: new RawPoolStore(), budgetBytes: 1 });
	expect(a.seed).not.toBe(b.seed);
	expect(
		swapDeltaStore({ rows: mapRows(), beneath: new RawPoolStore(), budgetBytes: 1, seed: 42 })
			.seed
	).toBe(42);
	expect(a).toBeInstanceOf(DeltaPageStore);
});

// a store whose writes fail once `broken` is set, as a spent row budget does
function breakable() {
	const inner = new RawPoolStore();
	const store = Object.assign(Object.create(inner) as RawPoolStore, { broken: false });
	store.write = (p: number, bytes: Uint8Array) => {
		if (store.broken) throw new Error('no rows left');
		inner.write(p, bytes);
	};
	return store;
}

test('a failed spill leaves the page as it was', () => {
	const beneath = breakable();
	const store = swapDeltaStore({ rows: mapRows(), beneath, budgetBytes: 200, seed: 7 });
	const small = new Uint8Array(PAGE);
	small[0] = 1;
	store.write(3, small);
	beneath.broken = true;
	expect(() => store.write(3, noise(9))).toThrow('no rows left');
	sameBytes(readBack(store, 3, PAGE), small);
	expect(() => store.write(4, noise(11))).toThrow('no rows left');
	expect(() => readBack(store, 4, PAGE)).toThrow('no stored page 4');
});

test('rebase makes a written page its own reference', () => {
	const store = swapDeltaStore({
		rows: mapRows(),
		beneath: new RawPoolStore(),
		budgetBytes: 1 << 20,
		seed: 7
	});
	const warm = noise(5);
	store.write(1, warm);
	store.rebase(1, warm);
	sameBytes(readBack(store, 1, PAGE), warm);
	const next = warm.slice();
	next[64] = next[64]! ^ 1;
	const before = store.stats.changedBlocks;
	store.write(1, next);
	expect(store.stats.changedBlocks - before).toBe(1);
	sameBytes(readBack(store, 1, PAGE), next);
});

test('the row budget stops a capture and leaves the page readable', () => {
	const store = swapDeltaStore({
		rows: mapRows(),
		beneath: new RawPoolStore(),
		budgetBytes: 1 << 20,
		rowBudget: 1,
		seed: 7
	});
	const a = noise(1);
	const b = noise(2);
	store.write(1, a);
	store.write(2, b);
	store.rebase(1, a);
	expect(() => store.rebase(2, b)).toThrow(SpillBudgetSpent);
	sameBytes(readBack(store, 2, PAGE), b);
	expect(store.spillWrites).toBe(1);
	store.spillWrites = 0;
	store.rebase(2, b);
	sameBytes(readBack(store, 2, PAGE), b);
});

test('a beneath store with no residentBytes counts its stored bytes', () => {
	const held = new Map<number, Uint8Array>();
	const beneath = {
		storedBytes: 0,
		write(p: number, bytes: Uint8Array) {
			held.set(p, bytes.slice());
			this.storedBytes += bytes.length;
		},
		read(p: number, into: Uint8Array) {
			into.set(held.get(p)!);
		}
	};
	const store = swapDeltaStore({ rows: mapRows(), beneath, budgetBytes: 1, seed: 7 });
	store.write(1, noise(3));
	expect(store.residentBytes).toBe(PAGE);
	expect(() => {
		store.spillWrites = 4;
	}).toThrow(RangeError);
});
