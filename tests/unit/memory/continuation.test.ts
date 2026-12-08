import assert from 'node:assert/strict';
import { DatabaseSync } from 'node:sqlite';
import { test } from 'vitest';
import { sqlDerivedCheckpointStore } from '../../../src/derived/checkpoint.ts';
import {
	CheckpointError,
	changedPages,
	cpuSignal,
	halvedBudget,
	hashPages,
	loadCheckpoint,
	memoryCheckpointStore,
	peekCheckpoint,
	runSlice,
	saveCheckpoint,
	sqlCheckpointStore,
	type CheckpointStore,
	type DurableObjectStorage,
	type LoadOptions,
	type StopReason
} from '../../../src/memory/continuation.ts';

const PAGE = 65536;
const STEPS = 4096;
const SIGNAL = 1024;
const CELLS = 8192;

interface Hooks {
	beforeInsert?: () => void;
	beforeSync?: () => void;
}

// a durable object's storage over an in-memory SQLite database; a new object stands for a new isolate.
// with crash set, a write survives a kill only once sync() has returned
function openStorage(
	db: DatabaseSync,
	log: string[] = [],
	hooks: Hooks = {},
	crash = false
): DurableObjectStorage {
	if (crash && !db.isTransaction) db.exec('BEGIN');
	const sql = {
		exec(query: string, ...bindings: (string | number | null | ArrayBuffer)[]) {
			const args = bindings.map((value) =>
				value instanceof ArrayBuffer ? new Uint8Array(value) : value
			);
			const reading = /^\s*SELECT/i.test(query);
			const writing = /^\s*(INSERT|DELETE|UPDATE)/i.test(query);
			if (writing) log.push(`write ${query.split(/\s+/).slice(0, 3).join(' ')}`);
			if (/^\s*INSERT INTO \S*groups/i.test(query)) hooks.beforeInsert?.();
			const statement = db.prepare(query);
			const rows = reading ? (statement.all(...args) as Record<string, unknown>[]) : [];
			if (!reading) statement.run(...args);
			return { toArray: () => rows };
		}
	};
	return {
		sql,
		transactionSync<T>(closure: () => T): T {
			const [open, close, undo] = crash
				? ['SAVEPOINT t', 'RELEASE t', 'ROLLBACK TO t; RELEASE t']
				: ['BEGIN', 'COMMIT', 'ROLLBACK'];
			db.exec(open);
			try {
				const value = closure();
				db.exec(close);
				return value;
			} catch (error) {
				db.exec(undo);
				throw error;
			}
		},
		async sync() {
			hooks.beforeSync?.();
			log.push('sync');
			if (crash) {
				db.exec('COMMIT');
				db.exec('BEGIN');
			}
		},
		async setAlarm() {
			log.push('alarm');
		}
	} as unknown as DurableObjectStorage;
}

// a guest of linear memory: a step counter, a signal word and scattered writes into the cells
function guestOver(memory: WebAssembly.Memory, target = Infinity) {
	const view = () => new DataView(memory.buffer);
	const guest = {
		signalAt: Infinity,
		steps: () => view().getUint32(STEPS, true),
		run(budget: number): StopReason {
			for (let i = 0; i < budget; i++) {
				const n = guest.steps();
				if (n >= target) return 'finished';
				view().setUint32(STEPS, n + 1, true);
				const cells = (memory.buffer.byteLength - CELLS) / 4;
				view().setUint32(CELLS + ((n * 7) % cells) * 4, n, true);
				if (guest.steps() === guest.signalAt) view().setUint32(SIGNAL, 24, true);
				if (view().getUint32(SIGNAL, true)) return 'signal';
			}
			return 'budget';
		}
	};
	return guest;
}

const signalWord = (memory: WebAssembly.Memory) => ({
	address: SIGNAL,
	get raised() {
		return new DataView(memory.buffer).getUint32(SIGNAL, true) !== 0;
	},
	clear() {
		new DataView(memory.buffer).setUint32(SIGNAL, 0, true);
	}
});

const section = (id: number, body: number[]) => [id, body.length, ...body];
const name = (text: string) => [text.length, ...new TextEncoder().encode(text)];

function moduleBytes({
	memory,
	signal
}: {
	memory: boolean;
	signal: boolean;
}): Uint8Array<ArrayBuffer> {
	const exports: number[][] = [];
	if (memory) exports.push([...name('memory'), 0x02, 0x00]);
	if (signal) exports.push([...name('__instance_signal'), 0x03, 0x00]);
	return new Uint8Array([
		0x00,
		0x61,
		0x73,
		0x6d,
		0x01,
		0x00,
		0x00,
		0x00,
		...(memory ? section(5, [1, 0x00, 1]) : []),
		// i32 global, immutable, initialised to 1024 (the signal word address)
		...(signal ? section(6, [1, 0x7f, 0x00, 0x41, 0x80, 0x08, 0x0b]) : []),
		...(exports.length ? section(7, [exports.length, ...exports.flat()]) : [])
	]);
}

function referenceHash(bytes: Uint8Array): number[] {
	const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
	const out: number[] = [];
	for (let base = 0; base < bytes.length; base += PAGE) {
		let h = 0x243f6a8885a308d3n;
		for (let i = 0; i < PAGE; i += 8) {
			h = BigInt.asUintN(64, (h ^ view.getBigUint64(base + i, true)) * 0x9e3779b97f4a7c15n);
			h ^= h >> 32n;
		}
		out.push(Number(h & 0xffffffffn), Number(h >> 32n));
	}
	return out;
}

test('hashPages matches a BigInt reference on aligned and unaligned input', () => {
	const bytes = new Uint8Array(2 * PAGE);
	for (let i = 0; i < bytes.length; i++) bytes[i] = (i * 131 + (i >> 9)) & 0xff;
	assert.deepEqual([...hashPages(bytes)], referenceHash(bytes));
	const shifted = new Uint8Array(2 * PAGE + 1);
	shifted.set(bytes, 1);
	assert.deepEqual([...hashPages(shifted.subarray(1))], referenceHash(bytes));
	const memory = new WebAssembly.Memory({ initial: 1 });
	assert.deepEqual([...hashPages(memory)], referenceHash(new Uint8Array(memory.buffer)));
});

test('hashPages refuses a length that is not whole pages', () => {
	assert.throws(() => hashPages(new Uint8Array(PAGE + 1)), RangeError);
});

test('changedPages: first checkpoint, unchanged, grown memory', () => {
	const first = hashPages(new Uint8Array(2 * PAGE));
	assert.deepEqual(changedPages(first, undefined), [0, 1]);
	assert.deepEqual(changedPages(first, first), []);
	const bytes = new Uint8Array(3 * PAGE);
	bytes[PAGE + 5] = 1;
	assert.deepEqual(changedPages(hashPages(bytes), first), [1, 2]);
	assert.throws(() => changedPages(new Uint32Array(3), undefined), RangeError);
});

test('cpuSignal reads the exported word, and returns undefined without it', () => {
	const instance = new WebAssembly.Instance(
		new WebAssembly.Module(moduleBytes({ memory: true, signal: true }))
	);
	const signal = cpuSignal(instance)!;
	const memory = instance.exports.memory as WebAssembly.Memory;
	assert.equal(signal.address, SIGNAL);
	assert.equal(signal.raised, false);
	new DataView(memory.buffer).setUint32(SIGNAL, 24, true);
	assert.equal(signal.raised, true);
	signal.clear();
	assert.equal(signal.raised, false);

	const plain = new WebAssembly.Instance(
		new WebAssembly.Module(moduleBytes({ memory: true, signal: false }))
	);
	assert.equal(cpuSignal(plain), undefined);
	const unbound = new WebAssembly.Instance(
		new WebAssembly.Module(moduleBytes({ memory: false, signal: true }))
	);
	assert.throws(() => cpuSignal(unbound), TypeError);
});

test('round trip: save, load into a fresh memory, read state and globals back', () => {
	const stores = [
		['memory', () => memoryCheckpointStore()],
		['sql', () => sqlCheckpointStore(openStorage(new DatabaseSync(':memory:')).sql)]
	] as const;
	for (const [label, make] of stores) {
		const store = make();
		const memory = new WebAssembly.Memory({ initial: 2, maximum: 8 });
		new Uint8Array(memory.buffer).set([1, 2, 3], 70000);
		const global = new WebAssembly.Global({ value: 'i64', mutable: true }, 7n);
		const saved = saveCheckpoint(store, memory, {
			globals: { lcg: global },
			stateJson: { at: 3 }
		});
		assert.equal(saved.epoch, 1, label);
		assert.equal(saved.pagesWritten, 2, label);
		assert.equal(saved.bytesWritten, 2 * PAGE, label);

		const target = new WebAssembly.Memory({ initial: 1, maximum: 8 });
		const restoredGlobal = new WebAssembly.Global({ value: 'i64', mutable: true }, 0n);
		const loaded = loadCheckpoint(store, target, { globals: { lcg: restoredGlobal } })!;
		assert.equal(loaded.epoch, 1, label);
		assert.deepEqual(loaded.json<{ at: number }>(), { at: 3 }, label);
		assert.equal(restoredGlobal.value, 7n, label);
		assert.equal(target.buffer.byteLength, 2 * PAGE, label);
		assert.deepEqual(new Uint8Array(target.buffer), new Uint8Array(memory.buffer), label);
	}
	assert.equal(
		loadCheckpoint(memoryCheckpointStore(), new WebAssembly.Memory({ initial: 1 })),
		undefined
	);
});

test('saveCheckpoint takes state or stateJson, not both', () => {
	const memory = new WebAssembly.Memory({ initial: 1 });
	assert.throws(
		() => saveCheckpoint(memoryCheckpointStore(), memory, { state: 'a', stateJson: 1 }),
		TypeError
	);
	const store = memoryCheckpointStore();
	saveCheckpoint(store, memory, { state: 'raw' });
	assert.equal(loadCheckpoint(store, new WebAssembly.Memory({ initial: 1 }))!.state, 'raw');
});

test('a corrupted stored page is refused with code hash and leaves memory alone', () => {
	const db = new DatabaseSync(':memory:');
	const store = sqlCheckpointStore(openStorage(db).sql);
	const memory = new WebAssembly.Memory({ initial: 1 });
	new Uint8Array(memory.buffer).fill(9);
	saveCheckpoint(store, memory);
	const row = db.prepare('SELECT g, bytes FROM continuation_groups').get() as {
		g: number;
		bytes: Uint8Array;
	};
	const bytes = new Uint8Array(row.bytes);
	bytes[5]! ^= 1;
	db.prepare('UPDATE continuation_groups SET bytes = ? WHERE g = ?').run(bytes, row.g);
	const target = new WebAssembly.Memory({ initial: 1 });
	assert.throws(
		() => loadCheckpoint(store, target),
		(error: unknown) => error instanceof CheckpointError && error.code === 'hash'
	);
	assert.equal(new Uint8Array(target.buffer)[0], 0);
});

test('a memory larger than the checkpoint is refused with code size', () => {
	const store = memoryCheckpointStore();
	saveCheckpoint(store, new WebAssembly.Memory({ initial: 1 }));
	assert.throws(
		() => loadCheckpoint(store, new WebAssembly.Memory({ initial: 2 })),
		(error: unknown) => error instanceof CheckpointError && error.code === 'size'
	);
});

test('a global present on one side only is refused with code global', () => {
	const store = memoryCheckpointStore();
	const memory = new WebAssembly.Memory({ initial: 1 });
	saveCheckpoint(store, memory, {
		globals: { a: new WebAssembly.Global({ value: 'i32', mutable: true }, 1) }
	});
	assert.throws(
		() =>
			loadCheckpoint(store, memory, {
				globals: { b: new WebAssembly.Global({ value: 'i32', mutable: true }, 0) }
			}),
		(error: unknown) => error instanceof CheckpointError && error.code === 'global'
	);
	const plain = memoryCheckpointStore();
	saveCheckpoint(plain, memory);
	assert.throws(
		() =>
			loadCheckpoint(plain, memory, {
				globals: { a: new WebAssembly.Global({ value: 'i32' }, 0) }
			}),
		(error: unknown) => error instanceof CheckpointError && error.code === 'global'
	);
});

test('a page with no stored copy is refused with code manifest', () => {
	const db = new DatabaseSync(':memory:');
	const store = sqlCheckpointStore(openStorage(db).sql);
	saveCheckpoint(store, new WebAssembly.Memory({ initial: 1 }));
	db.exec('DELETE FROM continuation_groups');
	assert.throws(
		() => loadCheckpoint(store, new WebAssembly.Memory({ initial: 1 })),
		(error: unknown) => error instanceof CheckpointError && error.code === 'manifest'
	);
});

test('memoryCheckpointStore prunes older copies and rejects a repeated epoch', () => {
	const store = memoryCheckpointStore();
	const memory = new WebAssembly.Memory({ initial: 2 });
	saveCheckpoint(store, memory);
	new Uint8Array(memory.buffer)[10] = 1;
	saveCheckpoint(store, memory);
	assert.equal(store.pages(1, [0]).size, 0);
	assert.equal(store.pages(2, [0]).size, 1);
	assert.throws(() => store.commit({ ...store.latest()! }, new Map()), RangeError);
	assert.throws(
		() => store.commit({ ...store.latest()!, epoch: 9 }, new Map([[0, new Uint8Array(3)]])),
		RangeError
	);
});

test('sqlCheckpointStore prunes inside the commit and honours groupPages', () => {
	const db = new DatabaseSync(':memory:');
	const store = sqlCheckpointStore(openStorage(db).sql, { groupPages: 1, prefix: 'probe_' });
	const memory = new WebAssembly.Memory({ initial: 2 });
	saveCheckpoint(store, memory);
	new Uint8Array(memory.buffer)[10] = 1;
	saveCheckpoint(store, memory);
	const rows = db.prepare('SELECT COUNT(*) AS n FROM probe_groups').get() as { n: number };
	const manifests = db.prepare('SELECT COUNT(*) AS n FROM probe_manifest').get() as { n: number };
	assert.equal(rows.n, 2);
	assert.equal(manifests.n, 1);
	assert.equal(store.pages(1, [0]).size, 0);
	const target = new WebAssembly.Memory({ initial: 2 });
	loadCheckpoint(store, target);
	assert.deepEqual(new Uint8Array(target.buffer), new Uint8Array(memory.buffer));
});

test('bad store and save arguments throw typed errors', () => {
	const db = new DatabaseSync(':memory:');
	assert.throws(() => sqlCheckpointStore(openStorage(db).sql, { prefix: 'a-b' }), TypeError);
	assert.throws(() => sqlCheckpointStore(openStorage(db).sql, { groupPages: 0 }), RangeError);
});

// runSlice cases: one isolate is a storage object plus its memory; a move makes new ones over the same database
const KILLED = new Error('invocation killed');

function world(target = Infinity, crash = false) {
	const db = new DatabaseSync(':memory:');
	const log: string[] = [];
	const hooks: Hooks = {};
	let storage = openStorage(db, log, hooks, crash);
	let memory = new WebAssembly.Memory({ initial: 2, maximum: 16 });
	let guest = guestOver(memory, target);
	let dying = false;
	const slice = async (
		options: {
			initialBudget?: number;
			within?: () => void;
			identity?: Record<string, string>;
			expectEpoch?: number;
		} = {}
	) => {
		log.push('slice');
		return runSlice({
			storage,
			memory,
			signal: signalWord(memory),
			initialBudget: options.initialBudget ?? 100,
			...(options.within ? { within: options.within } : {}),
			...(options.identity ? { identity: options.identity } : {}),
			...(options.expectEpoch !== undefined ? { expectEpoch: options.expectEpoch } : {}),
			run(n) {
				log.push('run');
				if (dying) {
					dying = false;
					throw KILLED;
				}
				return guest.run(n);
			},
			steps: () => guest.steps()
		});
	};
	const move = (target2 = target) => {
		storage = openStorage(db, log, hooks, crash);
		memory = new WebAssembly.Memory({ initial: 2, maximum: 16 });
		guest = guestOver(memory, target2);
	};
	return {
		db,
		log,
		hooks,
		slice,
		move,
		get guest() {
			return guest;
		},
		get memory() {
			return memory;
		},
		// the next run throws, and the slice rejects with KILLED
		dieInRun() {
			dying = true;
		},
		// the invocation ends where it stands: unsynced writes are gone and the isolate with them
		async kill(attempt: Promise<unknown>) {
			await assert.rejects(attempt, (error) => error === KILLED);
			db.exec('ROLLBACK');
			db.exec('BEGIN');
			move();
		}
	};
}

const marker = (w: ReturnType<typeof world>) =>
	({ ...w.db.prepare('SELECT k, budget, open FROM continuation_attempt').get() }) as {
		k: number;
		budget: number;
		open: number;
	};

test('runSlice in the same isolate does not restore', async () => {
	const w = world();
	const first = await w.slice();
	w.log.length = 0;
	const second = await w.slice();
	assert.equal(first.restored, false);
	assert.equal(second.restored, false);
	assert.equal(second.stop, 'budget');
	assert.equal(w.guest.steps(), 300);
	const sync = w.log.indexOf('sync');
	assert.ok(sync >= 0 && sync < w.log.indexOf('alarm'), w.log.join(' | '));
});

test('runSlice in a changed isolate restores the last checkpoint', async () => {
	const w = world();
	await w.slice();
	w.move();
	const moved = await w.slice();
	assert.equal(moved.restored, true);
	assert.equal(w.guest.steps(), 300);
});

test('a finished guest commits and does not re-arm', async () => {
	const w = world(150);
	await w.slice();
	w.log.length = 0;
	const done = await w.slice();
	assert.equal(done.finished, true);
	assert.equal(done.stop, 'finished');
	assert.equal(w.log.includes('alarm'), false);
});

test('a bookkeeping write is awaited before the guest runs', async () => {
	const w = world();
	await w.slice();
	await w.slice();
	w.guest.signalAt = w.guest.steps() + 50;
	await w.slice();
	w.guest.signalAt = Infinity;
	w.log.length = 0;
	await w.slice();
	const sync = w.log.lastIndexOf('sync', w.log.indexOf('run'));
	const write = w.log.findIndex((entry) => entry.startsWith('write'));
	assert.ok(write >= 0 && write < sync && sync < w.log.indexOf('run'), w.log.join(' | '));
});

test('the budget doubles, then follows 0.7 of the steps at a signal, then grows 2% per commit', async () => {
	const w = world();
	const budgets: number[] = [];
	budgets.push((await w.slice()).budget);
	budgets.push((await w.slice()).budget);
	w.guest.signalAt = w.guest.steps() + 150;
	const signalled = await w.slice();
	assert.equal(signalled.stop, 'signal');
	budgets.push(signalled.budget);
	w.guest.signalAt = Infinity;
	budgets.push((await w.slice()).budget);
	budgets.push((await w.slice()).budget);
	assert.deepEqual(budgets, [200, 400, 105, 107, 109]);
});

test('a signal stop writes nothing before the re-arm', async () => {
	const w = world();
	await w.slice();
	w.guest.signalAt = w.guest.steps() + 20;
	w.log.length = 0;
	const stopped = await w.slice();
	assert.equal(stopped.stop, 'signal');
	const from = w.log.indexOf('run');
	const alarm = w.log.indexOf('alarm');
	assert.ok(alarm > from);
	assert.equal(
		w.log.slice(from, alarm).some((entry) => entry.startsWith('write')),
		false
	);
});

test('a signal raised during the commit rolls it back and reports cut', async () => {
	const w = world();
	const first = await w.slice();
	assert.equal(first.epoch, 1);
	const memory = w.memory;
	let armed = true;
	w.hooks.beforeInsert = () => {
		if (armed) new DataView(memory.buffer).setUint32(SIGNAL, 24, true);
		armed = false;
	};
	const cut = await w.slice();
	assert.equal(cut.stop, 'cut');
	assert.equal(cut.epoch, 1);
	const newest = w.db
		.prepare('SELECT COUNT(*) AS n FROM continuation_groups WHERE epoch > 1')
		.get() as { n: number };
	assert.equal(newest.n, 0);
	const target = new WebAssembly.Memory({ initial: 2 });
	assert.equal(loadCheckpoint(sqlCheckpointStore(openStorage(w.db).sql), target)!.epoch, 1);
});

test('after a move that follows a signal stop, the budget comes back from the manifest', async () => {
	const w = world();
	await w.slice();
	w.guest.signalAt = w.guest.steps() + 150;
	const signalled = await w.slice();
	assert.equal(signalled.budget, 105);
	w.guest.signalAt = Infinity;
	w.move();
	const moved = await w.slice();
	assert.equal(moved.restored, true);
	assert.equal(moved.budget, 400);
});

test('runSlice refuses a non-positive initialBudget', async () => {
	const w = world();
	await assert.rejects(w.slice({ initialBudget: 0 }), RangeError);
});

// loss detection: a kill is the only thing that leaves an attempt with no commit after it
async function committed(w: ReturnType<typeof world>, count: number) {
	for (let i = 0; i < count; i++) await w.slice();
}

test('a killed attempt halves the budget at the next event and reports it', async () => {
	const w = world(Infinity, true);
	await committed(w, 2);
	w.dieInRun();
	await w.kill(w.slice());
	assert.deepEqual(marker(w), { k: 3, budget: 400, open: 1 });

	const retry = await w.slice();
	assert.deepEqual(retry.lost, { k: 3, from: 400, to: 200 });
	assert.equal(retry.restored, true);
	assert.equal(w.guest.steps(), 300 + 200);
	assert.equal(retry.budget, 204);
	assert.equal(retry.epoch, 3);
	assert.equal((await w.slice()).lost, undefined);
	assert.equal(marker(w).k, 4);
});

test('repeated kills reach the initial budget and stay there', async () => {
	const w = world(Infinity, true);
	await committed(w, 3);
	const seen: number[] = [];
	for (let i = 0; i < 5; i++) {
		w.dieInRun();
		await w.kill(w.slice());
		const { k, budget } = marker(w);
		assert.equal(k, 4);
		seen.push(budget);
	}
	assert.deepEqual(seen, [800, 400, 200, 100, 100]);
	const retry = await w.slice();
	assert.deepEqual(retry.lost, { k: 4, from: 100, to: 100 });
	assert.equal(retry.budget, 102);
});

test('a kill before the marker flush returns loses the marker, so the next event does not halve', async () => {
	const w = world(Infinity, true);
	await committed(w, 2);
	w.hooks.beforeSync = () => {
		w.hooks.beforeSync = undefined;
		throw KILLED;
	};
	await w.kill(w.slice());
	assert.equal(marker(w).k, 2);

	const retry = await w.slice();
	assert.equal(retry.lost, undefined);
	assert.equal(retry.restored, true);
	assert.equal(w.guest.steps(), 300 + 400);
	assert.equal(retry.budget, 800);
});

test('after a loss the budget grows 2% per commit, not double, and a signal still resets it', async () => {
	const w = world(Infinity, true);
	await committed(w, 2);
	w.dieInRun();
	await w.kill(w.slice());
	const budgets: number[] = [];
	budgets.push((await w.slice()).budget);
	budgets.push((await w.slice()).budget);
	w.guest.signalAt = w.guest.steps() + 150;
	const signalled = await w.slice();
	assert.equal(signalled.stop, 'signal');
	budgets.push(signalled.budget);
	w.guest.signalAt = Infinity;
	budgets.push((await w.slice()).budget);
	assert.deepEqual(budgets, [204, 208, 105, 107]);
});

test('a restore keeps the measured flag, so the budget does not double after a signal', async () => {
	const w = world();
	await w.slice();
	w.guest.signalAt = w.guest.steps() + 150;
	await w.slice();
	w.guest.signalAt = Infinity;
	assert.equal((await w.slice()).budget, 107);
	w.move();
	const moved = await w.slice();
	assert.equal(moved.restored, true);
	assert.equal(moved.budget, 109);
});

test('a signal stop and a cut close the attempt, so a move after them is not a loss', async () => {
	const w = world();
	await w.slice();
	w.guest.signalAt = w.guest.steps() + 20;
	assert.equal((await w.slice()).stop, 'signal');
	w.guest.signalAt = Infinity;
	w.move();
	assert.equal((await w.slice()).lost, undefined);

	const memory = w.memory;
	w.hooks.beforeInsert = () => {
		w.hooks.beforeInsert = undefined;
		new DataView(memory.buffer).setUint32(SIGNAL, 24, true);
	};
	assert.equal((await w.slice()).stop, 'cut');
	w.move();
	assert.equal((await w.slice()).lost, undefined);
});

test('a run that throws in the same isolate is not a loss', async () => {
	const w = world();
	await w.slice();
	w.dieInRun();
	await assert.rejects(w.slice(), (error) => error === KILLED);
	assert.equal((await w.slice()).lost, undefined);
});

test('the attempt row is flushed after it is written and before the guest runs', async () => {
	const w = world();
	w.log.length = 0;
	await w.slice();
	const run = w.log.indexOf('run');
	const write = w.log.findIndex((entry) => entry.startsWith('write INSERT OR REPLACE'));
	assert.ok(write >= 0 && w.log.indexOf('sync', write) < run, w.log.join(' | '));
});

test('sqlCheckpointStore exposes flush only when it is given a sync', async () => {
	const db = new DatabaseSync(':memory:');
	const log: string[] = [];
	const storage = openStorage(db, log);
	assert.equal(sqlCheckpointStore(storage.sql).flush, undefined);
	const store = sqlCheckpointStore(storage.sql, { sync: () => storage.sync() });
	await store.flush!();
	assert.deepEqual(log, ['sync']);
	assert.equal(memoryCheckpointStore().flush, undefined);
});

// #region bounded peak, guards, reporting
function patterned(pages: number, maximum = 64): WebAssembly.Memory {
	const memory = new WebAssembly.Memory({ initial: pages, maximum });
	const bytes = new Uint8Array(memory.buffer);
	for (let i = 0; i < bytes.length; i++) bytes[i] = (i * 31 + (i >> 16) * 7 + 1) & 0xff;
	return memory;
}

const freshSql = (db = new DatabaseSync(':memory:')) => sqlCheckpointStore(openStorage(db).sql);

function restoredOf(store: CheckpointStore, options: LoadOptions = {}): Uint8Array {
	const target = new WebAssembly.Memory({ initial: 1, maximum: 64 });
	loadCheckpoint(store, target, options);
	return new Uint8Array(target.buffer);
}

// the same store with its optional members taken away
function bare(store: CheckpointStore): CheckpointStore {
	return {
		latest: () => store.latest(),
		pages: (epoch, indexes) => store.pages(epoch, indexes),
		commit: (manifest, pages) => store.commit(manifest, pages)
	};
}

test('a store that declares copiesPages gets views of the live memory, any other gets copies', () => {
	const memory = patterned(3);
	for (const [declared, viewed] of [
		[true, true],
		[false, false],
		[undefined, false]
	] as const) {
		const inner = memoryCheckpointStore();
		let seen: Map<number, Uint8Array> | undefined;
		const store: CheckpointStore = {
			...bare(inner),
			...(declared === undefined ? {} : { copiesPages: declared }),
			commit(manifest, pages) {
				seen = pages;
				return inner.commit(manifest, pages);
			}
		};
		saveCheckpoint(store, memory);
		assert.equal(seen!.get(1)!.buffer === memory.buffer, viewed, String(declared));
	}
});

test('a store that copies inside commit survives later writes; one that keeps the bytes needs the copy', () => {
	const original = new Uint8Array(patterned(3).buffer).slice();
	const copying = (): CheckpointStore => {
		const inner = memoryCheckpointStore();
		return {
			...bare(inner),
			copiesPages: true,
			commit: (manifest, pages) =>
				inner.commit(
					manifest,
					new Map([...pages].map(([index, bytes]) => [index, bytes.slice()]))
				)
		};
	};
	const keeping = memoryCheckpointStore();
	assert.equal(keeping.copiesPages, undefined);
	for (const store of [copying(), keeping]) {
		const memory = patterned(3);
		saveCheckpoint(store, memory);
		new Uint8Array(memory.buffer).fill(0xee);
		assert.deepEqual(restoredOf(store), original);
	}
	// a store that claims to copy and does not is caught by the page hashes
	const lying: CheckpointStore = { ...memoryCheckpointStore(), copiesPages: true };
	const memory = patterned(3);
	saveCheckpoint(lying, memory);
	new Uint8Array(memory.buffer).fill(0xee);
	assert.throws(
		() => restoredOf(lying),
		(error: unknown) => error instanceof CheckpointError && error.code === 'hash'
	);
});

test('the SQL store declares copiesPages and the memory store does not', () => {
	assert.equal(freshSql().copiesPages, true);
	assert.equal(memoryCheckpointStore().copiesPages, undefined);
});

test('batched loads equal the default load for every store shape and batch size', () => {
	const memory = patterned(7);
	const flavours: [string, () => CheckpointStore][] = [
		['memory', () => memoryCheckpointStore()],
		['memory without readPages', () => bare(memoryCheckpointStore())],
		['sql', () => freshSql()]
	];
	for (const [label, make] of flavours) {
		const store = make();
		saveCheckpoint(store, memory);
		const expected = restoredOf(store);
		assert.deepEqual(expected, new Uint8Array(memory.buffer), label);
		for (const batchPages of [1, 3, 7, 100])
			assert.deepEqual(restoredOf(store, { batchPages }), expected, `${label} ${batchPages}`);
	}
});

test('a batched load reads through readPages when the store has it, and pages when not', () => {
	const inner = freshSql();
	saveCheckpoint(inner, patterned(5));
	const calls: string[] = [];
	const spy: CheckpointStore = {
		...inner,
		pages(epoch, indexes) {
			calls.push(`pages ${indexes.length}`);
			return inner.pages(epoch, indexes);
		},
		readPages(epoch, indexes, visit) {
			calls.push(`read ${indexes.length}`);
			inner.readPages!(epoch, indexes, visit);
		}
	};
	restoredOf(spy, { batchPages: 2 });
	assert.deepEqual(calls, ['read 2', 'read 2', 'read 1']);
	calls.length = 0;
	restoredOf({ ...spy, readPages: undefined }, { batchPages: 2 });
	assert.deepEqual(calls, ['pages 2', 'pages 2', 'pages 1']);
	calls.length = 0;
	restoredOf(spy);
	assert.deepEqual(calls, ['pages 5']);
});

test('readPages visits pages in order, skips pages with no copy and matches pages()', () => {
	for (const store of [freshSql(), memoryCheckpointStore()]) {
		saveCheckpoint(store, patterned(4));
		const seen: number[] = [];
		const copies = new Map<number, Uint8Array>();
		store.readPages!(1, [0, 2, 3, 40], (index, bytes) => {
			seen.push(index);
			copies.set(index, bytes.slice());
		});
		assert.deepEqual(seen, [0, 2, 3]);
		for (const [index, bytes] of store.pages(1, [0, 2, 3, 40]))
			assert.deepEqual(copies.get(index), bytes);
	}
});

test('a hash failure in batch mode names the first bad page and leaves later pages unwritten', () => {
	const db = new DatabaseSync(':memory:');
	const store = freshSql(db);
	const memory = patterned(6);
	saveCheckpoint(store, memory);
	const row = db.prepare('SELECT g, bytes FROM continuation_groups').get() as {
		g: number;
		bytes: Uint8Array;
	};
	const damaged = new Uint8Array(row.bytes);
	damaged[3 * PAGE + 10]! ^= 1;
	damaged[5 * PAGE + 10]! ^= 1;
	db.prepare('UPDATE continuation_groups SET bytes = ? WHERE g = ?').run(damaged, row.g);

	const target = new WebAssembly.Memory({ initial: 6, maximum: 64 });
	new Uint8Array(target.buffer).fill(7);
	assert.throws(
		() => loadCheckpoint(store, target, { batchPages: 2 }),
		(error: unknown) =>
			error instanceof CheckpointError &&
			error.code === 'hash' &&
			/page 3 /.test(error.message)
	);
	const after = new Uint8Array(target.buffer);
	assert.deepEqual(
		after.subarray(0, 3 * PAGE),
		new Uint8Array(memory.buffer).subarray(0, 3 * PAGE)
	);
	assert.ok(after.subarray(3 * PAGE).every((byte) => byte === 7));
	// the default load refuses the same checkpoint and writes nothing
	const whole = new WebAssembly.Memory({ initial: 6, maximum: 64 });
	assert.throws(() => loadCheckpoint(store, whole), /first 3/);
	assert.ok(new Uint8Array(whole.buffer).every((byte) => byte === 0));
});

test('batchPages must be a positive integer and a missing page is refused in batch mode', () => {
	const store = freshSql();
	saveCheckpoint(store, patterned(3));
	const target = () => new WebAssembly.Memory({ initial: 1, maximum: 8 });
	for (const bad of [0, -1, 1.5, Number.NaN])
		assert.throws(() => loadCheckpoint(store, target(), { batchPages: bad }), RangeError);
	const dropping: CheckpointStore = {
		...store,
		readPages: (epoch, indexes, visit) =>
			store.readPages!(
				epoch,
				indexes.filter((index) => index !== 1),
				visit
			)
	};
	assert.throws(
		() => loadCheckpoint(dropping, target(), { batchPages: 2 }),
		(error: unknown) => error instanceof CheckpointError && error.code === 'manifest'
	);
	assert.throws(
		() =>
			loadCheckpoint({ ...bare(store), pages: () => new Map() }, target(), { batchPages: 2 }),
		(error: unknown) => error instanceof CheckpointError && error.code === 'manifest'
	);
});

test('batched loads keep the size and global checks before any write', () => {
	const store = memoryCheckpointStore();
	saveCheckpoint(store, patterned(2));
	const big = new WebAssembly.Memory({ initial: 3, maximum: 8 });
	assert.throws(
		() => loadCheckpoint(store, big, { batchPages: 1 }),
		(error: unknown) => error instanceof CheckpointError && error.code === 'size'
	);
	const small = new WebAssembly.Memory({ initial: 1, maximum: 1 });
	assert.throws(
		() => loadCheckpoint(store, small, { batchPages: 1 }),
		(error: unknown) => error instanceof CheckpointError && error.code === 'size'
	);
	assert.ok(new Uint8Array(small.buffer).every((byte) => byte === 0));
	const global = new WebAssembly.Global({ value: 'i32', mutable: true }, 0);
	assert.throws(
		() =>
			loadCheckpoint(store, new WebAssembly.Memory({ initial: 1 }), {
				batchPages: 1,
				globals: { g: global }
			}),
		(error: unknown) => error instanceof CheckpointError && error.code === 'global'
	);
});

test('identity is stored with the checkpoint and checked on load', () => {
	const db = new DatabaseSync(':memory:');
	const store = freshSql(db);
	const memory = patterned(2);
	const identity = { binary: 'abc', driver: 'd1' };
	saveCheckpoint(store, memory, { identity });
	const reopened = freshSql(db);
	assert.deepEqual(reopened.latest()!.identity, identity);
	assert.deepEqual(restoredOf(reopened, { identity }), new Uint8Array(memory.buffer));
	assert.deepEqual(restoredOf(reopened), new Uint8Array(memory.buffer));
	const refused = (wanted: Record<string, string>) => {
		try {
			restoredOf(reopened, { identity: wanted });
		} catch (error) {
			assert.ok(error instanceof CheckpointError);
			return error;
		}
		throw new Error('expected a refusal');
	};
	const changed = refused({ binary: 'abc', driver: 'd2' });
	assert.equal(changed.code, 'identity');
	assert.match(changed.message, /driver/);
	assert.match(changed.message, /"d1"/);
	assert.match(
		refused({ binary: 'abc' }).message,
		/driver is "d1" in the checkpoint, absent here/
	);
	assert.match(refused({ ...identity, pack: '3' }).message, /pack is absent in the checkpoint/);
	// batch mode checks first too
	assert.throws(
		() => restoredOf(reopened, { identity: { binary: 'x' }, batchPages: 1 }),
		/binary/
	);
	assert.deepEqual(peekCheckpoint(reopened)!.identity, identity);
});

test('a checkpoint saved without identity loads when none is passed and is refused when one is', () => {
	const db = new DatabaseSync(':memory:');
	const store = freshSql(db);
	saveCheckpoint(store, patterned(1));
	// a manifest table from before identity existed gets its column when the store opens
	db.exec('ALTER TABLE continuation_manifest DROP COLUMN identity');
	const old = freshSql(db);
	assert.equal(old.latest()!.identity, undefined);
	assert.equal(restoredOf(old).length, PAGE);
	assert.throws(
		() => restoredOf(old, { identity: { binary: 'a' } }),
		(error: unknown) => error instanceof CheckpointError && error.code === 'identity'
	);
	saveCheckpoint(old, patterned(1), { identity: { binary: 'a' } });
	assert.doesNotThrow(() => restoredOf(freshSql(db), { identity: { binary: 'a' } }));
	for (const memoryStore of [memoryCheckpointStore()]) {
		saveCheckpoint(memoryStore, patterned(1));
		assert.throws(() => restoredOf(memoryStore, { identity: {} }), /no identity/);
	}
});

test('expectEpoch refuses a checkpoint at any other epoch', () => {
	const store = memoryCheckpointStore();
	const memory = patterned(1);
	saveCheckpoint(store, memory);
	saveCheckpoint(store, memory);
	assert.equal(
		loadCheckpoint(store, new WebAssembly.Memory({ initial: 1 }), { expectEpoch: 2 })!.epoch,
		2
	);
	assert.throws(
		() => loadCheckpoint(store, new WebAssembly.Memory({ initial: 1 }), { expectEpoch: 1 }),
		(error: unknown) =>
			error instanceof CheckpointError &&
			error.code === 'epoch' &&
			/epoch 2/.test(error.message) &&
			/expected 1/.test(error.message)
	);
});

test('saveCheckpoint reports stored bytes, rows and phases', () => {
	const memory = patterned(3);
	let tick = 0;
	const clock = [10, 14, 30];
	const saved = saveCheckpoint(freshSql(), memory, { now: () => clock[tick++]! });
	assert.deepEqual(saved.phases, { encodeMs: 4, commitMs: 16 });
	// one group row of 16 pages plus the manifest row, and the hash words bound to the manifest
	assert.equal(saved.rowsWritten, 2);
	assert.equal(saved.storedBytes, 16 * PAGE + 3 * 2 * 4);
	const again = saveCheckpoint(freshSql(), memory);
	assert.ok(again.phases.encodeMs >= 0 && again.phases.commitMs >= 0);

	const plain = saveCheckpoint(memoryCheckpointStore(), memory);
	assert.equal(plain.storedBytes, undefined);
	assert.equal(plain.rowsWritten, undefined);
	assert.equal(plain.bytesWritten, 3 * PAGE);
});

test('clear() empties the store and the next save starts again at epoch 1', () => {
	const db = new DatabaseSync(':memory:');
	const memory = patterned(3);
	for (const store of [freshSql(db), memoryCheckpointStore()]) {
		saveCheckpoint(store, memory);
		saveCheckpoint(store, memory);
		assert.equal(store.latest()!.epoch, 2);
		store.clear!();
		assert.equal(store.latest(), undefined);
		assert.equal(loadCheckpoint(store, new WebAssembly.Memory({ initial: 1 })), undefined);
		const again = saveCheckpoint(store, memory);
		assert.equal(again.epoch, 1);
		assert.equal(again.pagesWritten, 3);
	}
	assert.equal(
		(db.prepare('SELECT COUNT(*) AS n FROM continuation_manifest').get() as { n: number }).n,
		1
	);
});

test('peekCheckpoint reads epoch, pages, state and identity without touching memory', () => {
	const store = freshSql();
	assert.equal(peekCheckpoint(store), undefined);
	const memory = patterned(3);
	saveCheckpoint(store, memory, { stateJson: { cwd: '/app' }, identity: { binary: 'a' } });
	const seen = peekCheckpoint({
		...store,
		pages() {
			throw new Error('peek must not read pages');
		}
	})!;
	assert.equal(seen.epoch, 1);
	assert.equal(seen.pages, 3);
	assert.deepEqual(seen.json<{ cwd: string }>(), { cwd: '/app' });
	assert.deepEqual(seen.identity, { binary: 'a' });
	const stateless = memoryCheckpointStore();
	saveCheckpoint(stateless, memory);
	assert.equal(peekCheckpoint(stateless)!.json(), undefined);
	assert.equal(peekCheckpoint(stateless)!.identity, undefined);
});

test('saveCheckpoint inside a transaction the caller holds rolls back with it', () => {
	const db = new DatabaseSync(':memory:');
	const store = freshSql(db);
	const memory = patterned(2);
	db.exec('BEGIN');
	saveCheckpoint(store, memory);
	db.exec('ROLLBACK');
	assert.equal(freshSql(db).latest(), undefined);
	db.exec('BEGIN');
	saveCheckpoint(store, memory);
	db.exec('COMMIT');
	assert.equal(freshSql(db).latest()!.epoch, 1);
});

test('within writes in the commit transaction and a throw there rolls the checkpoint back', async () => {
	const w = world();
	w.db.exec('CREATE TABLE cursor (n INTEGER)');
	let calls = 0;
	const within = () => {
		calls++;
		w.db.prepare('INSERT INTO cursor (n) VALUES (?)').run(w.guest.steps());
	};
	await w.slice({ within });
	await w.slice({ within });
	assert.equal(calls, 2);
	assert.deepEqual(
		(w.db.prepare('SELECT n FROM cursor ORDER BY n').all() as { n: number }[]).map((r) => r.n),
		[100, 300]
	);

	const failing = world();
	await assert.rejects(
		failing.slice({
			within() {
				throw new Error('cursor write failed');
			}
		}),
		/cursor write failed/
	);
	const rows = failing.db.prepare('SELECT COUNT(*) AS n FROM continuation_manifest').get() as {
		n: number;
	};
	assert.equal(rows.n, 0);
});

test('a cut commit does not run within', async () => {
	const w = world();
	await w.slice();
	let calls = 0;
	const memory = w.memory;
	w.hooks.beforeInsert = () => new DataView(memory.buffer).setUint32(SIGNAL, 24, true);
	const cut = await w.slice({ within: () => calls++ });
	assert.equal(cut.stop, 'cut');
	assert.equal(calls, 0);
});

test('halvedBudget halves and never goes below the floor', () => {
	assert.equal(halvedBudget(400, 100), 200);
	assert.equal(halvedBudget(150, 100), 100);
	assert.equal(halvedBudget(101, 1), 50);
	assert.equal(halvedBudget(1), 1);
});

test('runSlice saves its identity and refuses to restore a checkpoint with another', async () => {
	const w = world();
	const identity = { binary: 'abc', driver: 'd1' };
	await w.slice({ identity });
	await w.slice({ identity });
	assert.deepEqual(freshSql(w.db).latest()!.identity, identity);

	// a new isolate with the same identity restores and carries on
	w.move();
	const restored = await w.slice({ identity });
	assert.equal(restored.restored, true);
	assert.equal(w.guest.steps(), 300 + 100 * 4);

	// another identity is refused before the guest runs
	w.move();
	w.log.length = 0;
	await assert.rejects(
		w.slice({ identity: { binary: 'abc', driver: 'd2' } }),
		(error: unknown) =>
			error instanceof CheckpointError &&
			error.code === 'identity' &&
			/driver/.test(error.message)
	);
	assert.equal(w.log.includes('run'), false);
	assert.equal(w.guest.steps(), 0);

	// the same isolate does not restore, so it does not compare
	const same = world();
	await same.slice({ identity });
	assert.equal((await same.slice({ identity: { binary: 'other' } })).restored, false);
});

test('runSlice expectEpoch is checked when a new isolate restores', async () => {
	const w = world();
	await w.slice();
	await w.slice();
	w.move();
	await assert.rejects(
		w.slice({ expectEpoch: 1 }),
		(error: unknown) =>
			error instanceof CheckpointError &&
			error.code === 'epoch' &&
			/epoch 2/.test(error.message)
	);
	assert.equal((await w.slice({ expectEpoch: 2 })).restored, true);
	// an empty store has nothing to compare
	assert.equal((await world().slice({ expectEpoch: 5 })).restored, false);
});
// #endregion

// #region copies and aliasing
type StoreFactory = (
	storage: DurableObjectStorage,
	hooks: { sync: () => Promise<void> }
) => CheckpointStore;

// one scattered word per step, so most pages change between commits
function sprawlingGuest(memory: WebAssembly.Memory, target: number) {
	const view = () => new DataView(memory.buffer);
	const words = (memory.buffer.byteLength - 8192) / 4;
	return {
		steps: () => view().getUint32(STEPS, true),
		run(budget: number): StopReason {
			for (let i = 0; i < budget; i++) {
				const n = view().getUint32(STEPS, true);
				if (n >= target) return 'finished';
				view().setUint32(STEPS, n + 1, true);
				view().setUint32(
					8192 + ((Math.imul(n + 1, 0x9e3779b1) >>> 0) % words) * 4,
					n,
					true
				);
			}
			return 'budget';
		}
	};
}

// each epoch is restored after the guest wrote past it and compared with the copy from its commit
// (the commit copies memory inside its transaction); returns the epochs compared
async function sliceAndCompare(makeStore: StoreFactory): Promise<number> {
	const storage = openStorage(new DatabaseSync(':memory:'));
	const memory = new WebAssembly.Memory({ initial: 8, maximum: 8 });
	const guest = sprawlingGuest(memory, 2000);
	const copies = new Map<number, Uint8Array>();
	let store: CheckpointStore | undefined;
	let compared = 0;
	const compare = (epoch: number) => {
		const restored = restoredOf(store!);
		assert.equal(
			Buffer.compare(restored, copies.get(epoch)!),
			0,
			`epoch ${epoch} differs from its commit`
		);
		compared++;
	};
	const run = (budget: number): StopReason => {
		const reason = guest.run(budget);
		const latest = store?.latest();
		if (latest) compare(latest.epoch);
		return reason;
	};
	const within = () => {
		copies.set(store!.latest()!.epoch, new Uint8Array(memory.buffer).slice());
	};
	let finished = false;
	while (!finished) {
		({ finished } = await runSlice({
			storage,
			memory,
			initialBudget: 64,
			run,
			steps: () => guest.steps(),
			within,
			store(hooks) {
				if (!store) store = makeStore(storage, hooks);
				return store;
			}
		}));
	}
	compare(store!.latest()!.epoch);
	return compared;
}

test('sliced SQL checkpoints restore every epoch byte for byte', async () => {
	const compared = await sliceAndCompare((storage, hooks) =>
		sqlCheckpointStore(storage.sql, { sync: hooks.sync })
	);
	assert.ok(compared >= 5, `only ${compared} epochs compared`);
});

test('sliced derived checkpoints restore every epoch byte for byte', async () => {
	const compared = await sliceAndCompare((storage, hooks) =>
		sqlDerivedCheckpointStore(storage.sql, { sync: hooks.sync })
	);
	assert.ok(compared >= 5, `only ${compared} epochs compared`);
});

test('the in-memory store, which takes copies, passes the same comparison', async () => {
	const compared = await sliceAndCompare(() => memoryCheckpointStore());
	assert.ok(compared >= 5, `only ${compared} epochs compared`);
});

test('a store that claims copiesPages but keeps views fails the comparison', async () => {
	await assert.rejects(
		sliceAndCompare(() => ({ ...memoryCheckpointStore(), copiesPages: true })),
		(error: unknown) => error instanceof CheckpointError && error.code === 'hash'
	);
});
// #endregion
