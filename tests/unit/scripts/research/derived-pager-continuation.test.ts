import binaryen from 'binaryen';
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
import { translate } from '../../../../scripts/research/elastic-translate.ts';
import {
	sqlCheckpointStore,
	type DurableObjectStorage
} from '../../../../src/memory/continuation.ts';
import { loadPagedCheckpoint, runPagedSlice } from '../../../../src/memory/paged-continuation.ts';

const PAGE = 65536;
const TOTAL = 4000;
// the layouts of the two translation page sizes, in their own page units
const layouts: Record<number, Layout> = {
	16: {
		tableBase: 4 * PAGE,
		identity: [[0, 5]],
		heapStart: 16,
		frameRuns: [
			[5, 9],
			[12, Infinity]
		]
	},
	12: {
		pageShift: 12,
		tableBits: 18,
		tableBase: 4 * PAGE,
		identity: [[0, 64]],
		heapStart: 256,
		frameRuns: [[320, Infinity]]
	}
};

// run(budget) stores i + 1 at slot i of a 40 page by 100 word grid and counts in a word at 256
const wat = `(module (import "env" "memory" (memory 20)) (global $sp (mut i32) (i32.const 65536))
	(func (export "run") (param $budget i32) (result i32) (local $i i32)
		(loop $l
			(local.set $i (i32.load (i32.const 256)))
			(if (i32.ge_u (local.get $i) (i32.const ${TOTAL})) (then (return (i32.const 1))))
			(i32.store
				(i32.add
					(i32.shl (i32.add (i32.const 16) (i32.rem_u (local.get $i) (i32.const 40))) (i32.const 16))
					(i32.shl (i32.div_u (local.get $i) (i32.const 40)) (i32.const 2)))
				(i32.add (local.get $i) (i32.const 1)))
			(i32.store (i32.const 256) (i32.add (local.get $i) (i32.const 1)))
			(local.set $budget (i32.sub (local.get $budget) (i32.const 1)))
			(br_if $l (local.get $budget)))
		(i32.const 0))
	(func (export "steps") (result i32) (i32.load (i32.const 256))))`;

function guestModule(shift: number) {
	const mod = binaryen.parseText(wat);
	mod.setFeatures(binaryen.Features.MVP);
	const bytes = mod.emitBinary();
	mod.dispose();
	const layout = layouts[shift]!;
	return new WebAssembly.Module(
		new Uint8Array(
			translate(bytes, {
				tableBase: layout.tableBase,
				staticLimit: 0,
				stackFloor: 0,
				pageShift: shift,
				...(layout.tableBits ? { tableBits: layout.tableBits } : {})
			}).bytes
		)
	);
}

function sqlOf(db: DatabaseSync): SqlLike {
	return {
		exec(query, ...bindings) {
			const args = bindings.map((v) => (v instanceof ArrayBuffer ? new Uint8Array(v) : v));
			const statement = db.prepare(query);
			const rows = /^\s*select/i.test(query)
				? (statement.all(...(args as never[])) as Record<string, unknown>[])
				: (statement.run(...(args as never[])), []);
			return { toArray: () => rows };
		}
	};
}

// a durable object's storage over one database that outlives every isolate
function storageOf(db: DatabaseSync): DurableObjectStorage {
	return {
		sql: sqlOf(db),
		transactionSync<T>(closure: () => T): T {
			db.exec('BEGIN');
			try {
				const value = closure();
				db.exec('COMMIT');
				return value;
			} catch (error) {
				db.exec('ROLLBACK');
				throw error;
			}
		},
		async sync() {},
		async setAlarm() {}
	} as unknown as DurableObjectStorage;
}

// a new isolate: new memory, new pager over an empty scratch store, new instance
function isolate(frames: number, poolBytes: number, shift = 16) {
	const layout = layouts[shift]!;
	const memory = new WebAssembly.Memory({
		initial: Math.max(20, physicalPagesFor(layout, frames))
	});
	const store = new TieredPageStore(new SqlBlockSpill(sqlOf(new DatabaseSync(':memory:'))), {
		poolBytes
	});
	const pager = new Pager({ memory, layout, frames, store, logicalBytes: 56 * PAGE });
	const instance = new WebAssembly.Instance(guestModule(shift), {
		env: { memory },
		folio: pager.imports.folio
	});
	const ex = instance.exports as { run(b: number): number; steps(): number };
	return { memory, pager, ex };
}

async function drive(frames: number, budget: number, poolBytes = 4096, shift = 16) {
	const db = new DatabaseSync(':memory:');
	const storage = storageOf(db);
	let events = 0;
	for (;;) {
		const { pager, ex } = isolate(frames, poolBytes, shift);
		events++;
		const out = await runPagedSlice({
			storage,
			guest: pager,
			initialBudget: budget,
			run: (b) => (ex.run(b) ? 'finished' : 'budget'),
			steps: () => ex.steps()
		});
		if (out.finished) return { db, storage, events, restored: out.restored };
		expect(events).toBeLessThan(200);
	}
}

function slotValues(pager: Pager) {
	const heap = new LogicalHeap(pager);
	const out: number[] = [];
	for (let i = 0; i < TOTAL; i++) {
		const at = (16 + (i % 40)) * PAGE + Math.floor(i / 40) * 4;
		out.push(new DataView(heap.read(at, 4).buffer).getUint32(0, true));
	}
	return out;
}

test('a paged guest finishes across isolates and every slot comes back exact', async () => {
	const { db, storage, events, restored } = await drive(4, 200);
	expect(events).toBeGreaterThanOrEqual(4);
	expect(restored).toBe(true);
	const { memory, pager } = isolate(4, 4096);
	const loaded = loadPagedCheckpoint(sqlCheckpointStore(storage.sql), pager);
	expect(loaded).toBeDefined();
	expect(new DataView(memory.buffer).getUint32(256, true)).toBe(TOTAL);
	const values = slotValues(pager);
	for (let i = 0; i < TOTAL; i++) if (values[i] !== i + 1) throw new Error(`slot ${i}`);
	db.close();
});

test('one big event and many small events end in the same logical memory', async () => {
	const big = await drive(4, 100000);
	const small = await drive(4, 40);
	expect(big.events).toBe(1);
	expect(small.events).toBeGreaterThanOrEqual(6);
	const a = isolate(4, 4096);
	const b = isolate(4, 4096);
	loadPagedCheckpoint(sqlCheckpointStore(big.storage.sql), a.pager);
	loadPagedCheckpoint(sqlCheckpointStore(small.storage.sql), b.pager);
	expect(slotValues(a.pager)).toEqual(slotValues(b.pager));
});

test('successive slices on one pager keep committing and keep the logical size', async () => {
	const db = new DatabaseSync(':memory:');
	const storage = storageOf(db);
	const { pager, ex } = isolate(4, 4096);
	await runPagedSlice({
		storage,
		guest: pager,
		initialBudget: 200,
		run: (b) => (ex.run(b) ? 'finished' : 'budget'),
		steps: () => ex.steps()
	});
	const store = sqlCheckpointStore(storage.sql);
	const first = store.latest()!;
	await runPagedSlice({
		storage,
		guest: pager,
		initialBudget: 200,
		run: (b) => (ex.run(b) ? 'finished' : 'budget'),
		steps: () => ex.steps()
	});
	const second = store.latest()!;
	expect(second.epoch).toBeGreaterThan(first.epoch);
	expect(second.byteLength).toBeGreaterThanOrEqual(first.byteLength);
	db.close();
});

test('a 4 KiB paged guest finishes across isolates and every slot comes back exact', async () => {
	const { db, storage, events } = await drive(24, 200, 4096, 12);
	expect(events).toBeGreaterThanOrEqual(4);
	const { memory, pager } = isolate(24, 4096, 12);
	expect(pager.pageBytes).toBe(4096);
	expect(pager.identityRanges).toEqual([[0, 4]]);
	expect(loadPagedCheckpoint(sqlCheckpointStore(storage.sql), pager)).toBeDefined();
	expect(new DataView(memory.buffer).getUint32(256, true)).toBe(TOTAL);
	const values = slotValues(pager);
	for (let i = 0; i < TOTAL; i++) if (values[i] !== i + 1) throw new Error(`slot ${i}`);
	db.close();
});

test('a 4 KiB and a 64 KiB guest end in the same logical memory', async () => {
	const small = await drive(24, 313, 4096, 12);
	const big = await drive(4, 100000, 4096, 16);
	const a = isolate(24, 4096, 12);
	const b = isolate(4, 4096, 16);
	loadPagedCheckpoint(sqlCheckpointStore(small.storage.sql), a.pager);
	loadPagedCheckpoint(sqlCheckpointStore(big.storage.sql), b.pager);
	expect(slotValues(a.pager)).toEqual(slotValues(b.pager));
});
