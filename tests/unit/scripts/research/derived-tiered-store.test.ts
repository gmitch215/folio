import { DatabaseSync } from 'node:sqlite';
import { expect, test } from 'vitest';
import {
	SqlBlockSpill,
	TieredPageStore,
	type SqlLike
} from '../../../../scripts/research/derived-tiered-store.ts';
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

// node:sqlite as the object's sql: exec returns rows, blobs come back as Uint8Array
function sqlite(): SqlLike {
	const db = new DatabaseSync(':memory:');
	return {
		exec(query, ...bindings) {
			const statement = db.prepare(query);
			const rows = /^\s*select/i.test(query)
				? (statement.all(...(bindings as never[])) as Record<string, unknown>[])
				: (statement.run(...(bindings as never[])), []);
			return { toArray: () => rows };
		}
	};
}

function content(page: number): Uint8Array {
	const out = new Uint8Array(PAGE);
	const v = new DataView(out.buffer);
	for (let i = 0; i < PAGE / 8; i++) {
		v.setUint32(i * 8, (page * 4096 + (i % 64) * 16) >>> 0, true);
		v.setUint32(i * 8 + 4, i % 7 === 0 ? page : 0, true);
	}
	return out;
}

function run(poolBytes: number) {
	const spill = new SqlBlockSpill(sqlite());
	const store = new TieredPageStore(spill, { poolBytes });
	const memory = new WebAssembly.Memory({ initial: physicalPagesFor(layout, 4) });
	const pager = new Pager({ memory, layout, frames: 4, store, logicalBytes: 56 * PAGE });
	const heap = new LogicalHeap(pager);
	for (let p = 0; p < 40; p++) heap.write(HEAP + p * PAGE, content(p));
	for (let pass = 0; pass < 2; pass++)
		for (let p = 39; p >= 0; p--)
			expect(Buffer.from(heap.read(HEAP + p * PAGE, PAGE))).toEqual(Buffer.from(content(p)));
	return { store, spill, pager };
}

test('a pool of a few blocks spills the rest to rows and every page comes back exact', () => {
	const { store, spill } = run(3 * 1024);
	expect(store.peakBytes).toBeLessThan(3 * 1024 + 70000);
	expect(store.storedBytes).toBeLessThanOrEqual(3 * 1024);
	expect(spill.rows).toBeGreaterThan(0);
	expect(store.spillReads).toBeGreaterThan(0);
});

test('a pool large enough for the heap never touches the spill', () => {
	const { store, spill } = run(64 * PAGE);
	expect(spill.rows).toBe(0);
	expect(store.spillWrites).toBe(0);
	expect(store.poolHits).toBeGreaterThan(0);
});

test('zero, incompressible and searched pages round trip', () => {
	const noise = new Uint8Array(PAGE);
	let x = 12345;
	for (let i = 0; i < PAGE; i++) noise[i] = (x = (x * 1103515245 + 12345) >>> 0) >>> 16;
	for (const search of [false, true]) {
		const store = new TieredPageStore(new SqlBlockSpill(sqlite()), {
			poolBytes: 1024,
			search
		});
		store.write(1, new Uint8Array(PAGE));
		store.write(2, noise);
		store.write(3, content(3));
		for (const [page, want] of [
			[1, new Uint8Array(PAGE)],
			[2, noise],
			[3, content(3)]
		] as const) {
			const out = new Uint8Array(PAGE);
			store.read(page, out);
			expect(Buffer.from(out)).toEqual(Buffer.from(want));
		}
	}
});

test('a page that was never written is not found', () => {
	const store = new TieredPageStore(new SqlBlockSpill(sqlite()), { poolBytes: 1024 });
	expect(() => store.read(3, new Uint8Array(PAGE))).toThrow('no stored page');
});
