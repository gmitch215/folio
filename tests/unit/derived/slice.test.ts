import assert from 'node:assert/strict';
import { DatabaseSync } from 'node:sqlite';
import { test } from 'vitest';
import { sqlDerivedCheckpointStore } from '../../../src/derived/checkpoint.ts';
import { runSlice, type DurableObjectStorage } from '../../../src/memory/continuation.ts';

const PAGE = 65536;
const STEPS = 4096;
const CELLS = 8192;
const TARGET = 3000;

// a durable object's storage over an in-memory SQLite database; a new wrapper stands for a new isolate
function storageOver(db: DatabaseSync): DurableObjectStorage {
	const sql = {
		exec(query: string, ...bindings: (string | number | null | ArrayBuffer)[]) {
			const args = bindings.map((v) => (v instanceof ArrayBuffer ? new Uint8Array(v) : v));
			const reading = /^\s*SELECT/i.test(query);
			const statement = db.prepare(query);
			const rows = reading ? (statement.all(...args) as Record<string, unknown>[]) : [];
			if (!reading) statement.run(...args);
			return { toArray: () => rows };
		}
	};
	return {
		sql,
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

function guest(memory: WebAssembly.Memory) {
	const view = () => new DataView(memory.buffer);
	return {
		steps: () => view().getUint32(STEPS, true),
		run(budget: number): 'finished' | 'budget' {
			for (let i = 0; i < budget; i++) {
				const n = view().getUint32(STEPS, true);
				if (n >= TARGET) return 'finished';
				view().setUint32(STEPS, n + 1, true);
				const cells = (memory.buffer.byteLength - CELLS) / 4;
				view().setUint32(CELLS + ((n * 7) % cells) * 4, n * 3, true);
			}
			return view().getUint32(STEPS, true) >= TARGET ? 'finished' : 'budget';
		}
	};
}

test('runSlice chains over a derived store and matches an uninterrupted run', async () => {
	const reference = new WebAssembly.Memory({ initial: 4, maximum: 8 });
	guest(reference).run(TARGET);
	const expected = new Uint8Array(reference.buffer).slice();

	const db = new DatabaseSync(':memory:');
	let finished = false;
	let restored = 0;
	for (let isolate = 0; isolate < 20 && !finished; isolate++) {
		const storage = storageOver(db);
		const memory = new WebAssembly.Memory({ initial: 4, maximum: 8 });
		const g = guest(memory);
		for (let slice = 0; slice < 3 && !finished; slice++) {
			const result = await runSlice({
				storage,
				memory,
				run: (budget) => g.run(budget),
				steps: g.steps,
				initialBudget: 400,
				store: (hooks) => sqlDerivedCheckpointStore(storage.sql, { ...hooks, maxChain: 2 })
			});
			if (result.restored) restored++;
			finished = result.finished;
		}
		if (finished) assert.deepEqual(new Uint8Array(memory.buffer), expected);
	}
	assert.ok(finished, 'the job finished');
	assert.ok(restored >= 1, 'at least one isolate restored from the derived store');
	const rows = db.prepare('SELECT COUNT(*) AS n FROM derived_rows').get() as { n: number };
	assert.ok(rows.n > 0 && rows.n <= 4 * 3, `derived rows ${rows.n}`);
	assert.equal(
		(
			db
				.prepare(
					"SELECT COUNT(*) AS n FROM sqlite_master WHERE name = 'continuation_groups'"
				)
				.get() as { n: number }
		).n,
		0
	);
});

test('the guard hook abandons a commit and leaves the previous checkpoint whole', async () => {
	const db = new DatabaseSync(':memory:');
	const storage = storageOver(db);
	let boom = false;
	const store = sqlDerivedCheckpointStore(storage.sql, {
		guard() {
			if (boom) throw new Error('signal');
		}
	});
	const memory = new WebAssembly.Memory({ initial: 2, maximum: 4 });
	const { saveCheckpoint, loadCheckpoint } = await import('../../../src/memory/continuation.ts');
	saveCheckpoint(store, memory);
	new Uint8Array(memory.buffer)[5] = 9;
	boom = true;
	assert.throws(() => saveCheckpoint(store, memory), /signal/);
	boom = false;
	const back = new WebAssembly.Memory({ initial: 2, maximum: 4 });
	loadCheckpoint(store, back);
	assert.equal(new Uint8Array(back.buffer)[5], 0);
	assert.equal(PAGE, 65536);
});
