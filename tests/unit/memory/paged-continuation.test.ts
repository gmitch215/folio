import assert from 'node:assert/strict';
import { DatabaseSync } from 'node:sqlite';
import { expect, test } from 'vitest';
import {
	memoryDerivedCheckpointStore,
	sqlDerivedCheckpointStore
} from '../../../src/derived/checkpoint.ts';
import {
	CheckpointError,
	hashPages,
	loadCheckpoint,
	memoryCheckpointStore,
	saveCheckpoint,
	sqlCheckpointStore,
	type CheckpointStore,
	type SqlStorage
} from '../../../src/memory/continuation.ts';
import {
	loadPagedCheckpoint,
	pagedCheckpoint,
	savePagedCheckpoint,
	type PagedGuest,
	type PageSource
} from '../../../src/memory/paged-continuation.ts';

const PAGE = 65536;

// identity pages 0 and 1 live in memory; heap pages 2 to 7 live in a map
class FakeGuest implements PagedGuest {
	memory = new WebAssembly.Memory({ initial: 4 });
	identityRanges = [[0, 2]] as const;
	logicalBytes = 8 * PAGE;
	pages = new Map<number, Uint8Array>();
	touched = new Set<number>();
	base: PageSource | undefined;
	flushes = 0;
	flush() {
		this.flushes++;
	}
	written() {
		return [...this.touched].sort((a, b) => a - b);
	}
	mark() {
		this.touched.clear();
	}
	readPage(page: number, into: Uint8Array) {
		into.set(this.pages.get(page) ?? new Uint8Array(PAGE));
	}
	attach(base: PageSource, logicalBytes: number) {
		this.base = base;
		this.logicalBytes = logicalBytes;
		this.pages.clear();
	}
	put(page: number, value: number) {
		this.pages.set(page, new Uint8Array(PAGE).fill(value));
		this.touched.add(page);
	}
}

test('a commit writes the changed pages and the changed identity pages, nothing else', () => {
	const guest = new FakeGuest();
	const store = memoryCheckpointStore();
	new Uint8Array(guest.memory.buffer)[5] = 9;
	guest.put(3, 7);
	guest.put(6, 8);
	const first = savePagedCheckpoint(store, guest, { stateJson: { n: 1 } });
	assert.deepEqual(first, { epoch: 1, pagesWritten: 3, bytesWritten: 3 * PAGE });
	assert.equal(guest.flushes, 1);
	assert.deepEqual(guest.written(), []);
	const idle = savePagedCheckpoint(store, guest);
	assert.equal(idle.pagesWritten, 0);
	guest.put(3, 11);
	assert.equal(savePagedCheckpoint(store, guest).pagesWritten, 1);
	assert.equal(store.latest()!.byteLength, 8 * PAGE);
});

test('a zero page is recorded in the manifest and stores no copy', () => {
	const guest = new FakeGuest();
	const store = memoryCheckpointStore();
	guest.put(2, 0);
	const out = savePagedCheckpoint(store, guest);
	assert.equal(out.pagesWritten, 0);
	const zero = hashPages(new Uint8Array(PAGE));
	assert.equal(store.latest()!.hashes[4], zero[0]);
	assert.equal(store.pages(1, [2]).size, 0);
});

test('a page that became zero reads as zero although an older copy exists', () => {
	const guest = new FakeGuest();
	const store = memoryCheckpointStore();
	guest.put(2, 5);
	savePagedCheckpoint(store, guest);
	guest.put(2, 0);
	savePagedCheckpoint(store, guest);
	const restored = new FakeGuest();
	loadPagedCheckpoint(store, restored);
	const into = new Uint8Array(PAGE).fill(1);
	assert.equal(restored.base!.read(2, into), false);
});

test('nothing is marked when the commit throws, and the retry writes the same pages', () => {
	const guest = new FakeGuest();
	const inner = memoryCheckpointStore();
	let fail = true;
	const store: CheckpointStore = {
		latest: () => inner.latest(),
		pages: (e, i) => inner.pages(e, i),
		commit(manifest, pages) {
			if (fail) throw new Error('cut');
			inner.commit(manifest, pages);
		}
	};
	guest.put(4, 3);
	expect(() => savePagedCheckpoint(store, guest)).toThrow('cut');
	assert.deepEqual(guest.written(), [4]);
	fail = false;
	assert.equal(savePagedCheckpoint(store, guest).pagesWritten, 1);
	assert.deepEqual(guest.written(), []);
});

test('a restore copies identity pages and reads heap pages on demand, verified', () => {
	const guest = new FakeGuest();
	const store = memoryCheckpointStore();
	new Uint8Array(guest.memory.buffer).set([1, 2, 3], PAGE + 10);
	guest.put(5, 42);
	const globals = { sp: new WebAssembly.Global({ value: 'i32', mutable: true }, 77) };
	savePagedCheckpoint(store, guest, { globals, state: 'host' });

	const fresh = new FakeGuest();
	const target = { sp: new WebAssembly.Global({ value: 'i32', mutable: true }, 0) };
	const loaded = loadPagedCheckpoint(store, fresh, { globals: target })!;
	assert.equal(loaded.epoch, 1);
	assert.equal(loaded.state, 'host');
	assert.equal(target.sp.value, 77);
	assert.deepEqual([...new Uint8Array(fresh.memory.buffer, PAGE + 10, 3)], [1, 2, 3]);
	assert.equal(fresh.logicalBytes, 8 * PAGE);
	const into = new Uint8Array(PAGE);
	assert.equal(fresh.base!.read(5, into), true);
	assert.equal(into[100], 42);
	assert.equal(fresh.base!.read(7, into), false);
	assert.equal(fresh.base!.read(99, into), false);

	const copy = store.pages(1, [5]).get(5)!;
	copy[0] = copy[0]! ^ 1;
	expect(() => fresh.base!.read(5, into)).toThrow(CheckpointError);
});

test('a paged checkpoint stores its identity and refuses another identity or epoch', () => {
	const guest = new FakeGuest();
	const store = memoryCheckpointStore();
	savePagedCheckpoint(store, guest, { identity: { binary: 'a' } });
	assert.deepEqual(store.latest()!.identity, { binary: 'a' });
	assert.ok(
		loadPagedCheckpoint(store, new FakeGuest(), { identity: { binary: 'a' }, expectEpoch: 1 })
	);
	for (const [options, code] of [
		[{ identity: { binary: 'b' } }, 'identity'],
		[{ expectEpoch: 2 }, 'epoch']
	] as const) {
		try {
			loadPagedCheckpoint(store, new FakeGuest(), options);
			assert.fail('loaded a checkpoint it should refuse');
		} catch (e) {
			assert.equal((e as CheckpointError).code, code);
		}
	}
});

function sqlOver(db: DatabaseSync): SqlStorage {
	return {
		exec(query: string, ...bindings: (string | number | null | ArrayBuffer)[]) {
			const args = bindings.map((v) => (v instanceof ArrayBuffer ? new Uint8Array(v) : v));
			const statement = db.prepare(query);
			if (/^\s*SELECT/i.test(query))
				return { toArray: () => statement.all(...args) as Record<string, unknown>[] };
			statement.run(...args);
			return { toArray: () => [] };
		}
	} as unknown as SqlStorage;
}

// the restored guest must read every logical page as the live guest holds it
function assertRestored(store: CheckpointStore, guest: FakeGuest, label: string) {
	const fresh = new FakeGuest();
	loadPagedCheckpoint(store, fresh);
	assert.deepEqual(
		new Uint8Array(fresh.memory.buffer, 0, 2 * PAGE),
		new Uint8Array(guest.memory.buffer, 0, 2 * PAGE),
		`${label} identity pages`
	);
	for (let page = 2; page < 8; page++) {
		const into = new Uint8Array(PAGE).fill(0xcc);
		if (!fresh.base!.read(page, into)) into.fill(0);
		const live = new Uint8Array(PAGE);
		guest.readPage(page, live);
		assert.deepEqual(into, live, `${label} page ${page}`);
	}
}

const pagedStores: [string, () => CheckpointStore][] = [
	[
		'derived sql',
		() => sqlDerivedCheckpointStore(sqlOver(new DatabaseSync(':memory:')), { maxChain: 2 })
	],
	['derived memory', () => memoryDerivedCheckpointStore({ maxChain: 2 })],
	[
		'derived sql, keyframe every commit',
		() => sqlDerivedCheckpointStore(sqlOver(new DatabaseSync(':memory:')), { maxChain: 1 })
	],
	['plain sql', () => sqlCheckpointStore(sqlOver(new DatabaseSync(':memory:')))],
	['plain memory', () => memoryCheckpointStore()]
];

for (const [label, make] of pagedStores) {
	test(`${label}: zero pages in a group are omitted on save and read back as zero`, () => {
		const guest = new FakeGuest();
		const store = make();
		new Uint8Array(guest.memory.buffer)[PAGE + 3] = 5;
		guest.put(3, 7);
		guest.put(6, 9);
		guest.put(5, 0);
		savePagedCheckpoint(store, guest);
		assertRestored(store, guest, 'first save');

		// a page that was zero becomes nonzero
		guest.put(4, 11);
		savePagedCheckpoint(store, guest);
		assertRestored(store, guest, 'zero page written');

		// a nonzero page next to zero pages changes
		guest.put(3, 13);
		savePagedCheckpoint(store, guest);
		assertRestored(store, guest, 'neighbour changed');

		// a nonzero page goes back to zero, and later saves still restore
		guest.put(6, 0);
		savePagedCheckpoint(store, guest);
		assertRestored(store, guest, 'page zeroed');
		for (let round = 0; round < 4; round++) {
			guest.put(2 + (round % 2), 20 + round);
			savePagedCheckpoint(store, guest);
			assertRestored(store, guest, `round ${round}`);
		}
	});
}

test('a derived store still refuses a page that has no block and a nonzero hash', () => {
	const zero = hashPages(new Uint8Array(PAGE));
	const hashes = new Uint32Array(12);
	for (let page = 0; page < 6; page++) hashes.set(zero, page * 2);
	hashes.set(hashPages(new Uint8Array(PAGE).fill(3)), 0);
	const commit = (wanted: Uint32Array) =>
		memoryDerivedCheckpointStore().commit(
			{ epoch: 1, byteLength: 6 * PAGE, hashes: wanted, globals: {} },
			new Map([[0, new Uint8Array(PAGE).fill(3)]])
		);
	// pages 1 to 5 hold zeros in the manifest, so their missing blocks are zero pages
	assert.doesNotThrow(() => commit(hashes));
	// page 3 claims content the store never received
	const claimed = hashes.slice();
	claimed.set(hashPages(new Uint8Array(PAGE).fill(2)), 6);
	assert.throws(
		() => commit(claimed),
		(error: unknown) =>
			error instanceof CheckpointError &&
			error.code === 'manifest' &&
			/page 3/.test(error.message)
	);
});

test('batched and whole loads agree on zero pages in the middle of a group', () => {
	const memory = new WebAssembly.Memory({ initial: 8, maximum: 16 });
	const bytes = new Uint8Array(memory.buffer);
	for (const page of [1, 4, 5, 7]) bytes.fill(page, page * PAGE, (page + 1) * PAGE);
	for (const [, make] of pagedStores.filter(([label]) => label.startsWith('derived'))) {
		const store = make();
		saveCheckpoint(store, memory);
		bytes.fill(0, 4 * PAGE, 5 * PAGE);
		bytes.fill(9, 2 * PAGE, 3 * PAGE);
		saveCheckpoint(store, memory);
		for (const batchPages of [undefined, 1, 3]) {
			const target = new WebAssembly.Memory({ initial: 1, maximum: 16 });
			loadCheckpoint(store, target, batchPages ? { batchPages } : {});
			assert.deepEqual(new Uint8Array(target.buffer), new Uint8Array(memory.buffer));
		}
		bytes.fill(4, 4 * PAGE, 5 * PAGE);
	}
});

test('a restore refuses mismatched globals and an empty store returns undefined', () => {
	const guest = new FakeGuest();
	const store = memoryCheckpointStore();
	assert.equal(loadPagedCheckpoint(store, guest), undefined);
	savePagedCheckpoint(store, guest, {
		globals: { sp: new WebAssembly.Global({ value: 'i32', mutable: true }, 1) }
	});
	try {
		loadPagedCheckpoint(store, new FakeGuest());
		assert.fail('loaded with a missing global');
	} catch (e) {
		assert.equal((e as CheckpointError).code, 'global');
	}
});

test('misuse is refused: a shrinking space, a ragged size, an identity or out of range page', () => {
	const guest = new FakeGuest();
	const store = memoryCheckpointStore();
	savePagedCheckpoint(store, guest);
	guest.logicalBytes = 4 * PAGE;
	try {
		savePagedCheckpoint(store, guest);
		assert.fail('saved a shrunk space');
	} catch (e) {
		assert.equal((e as CheckpointError).code, 'size');
	}
	guest.logicalBytes = 8 * PAGE + 5;
	expect(() => savePagedCheckpoint(store, guest)).toThrow(RangeError);
	guest.logicalBytes = 8 * PAGE;
	guest.touched.add(1);
	expect(() => savePagedCheckpoint(store, guest)).toThrow(RangeError);
	guest.touched.clear();
	guest.touched.add(8);
	expect(() => savePagedCheckpoint(store, guest)).toThrow(RangeError);
	expect(() => savePagedCheckpoint(store, guest, { state: 'a', stateJson: 1 })).toThrow(
		TypeError
	);
});

test('pagedCheckpoint exposes the save and load pair for runSlice', () => {
	const guest = new FakeGuest();
	const store = memoryCheckpointStore();
	const pair = pagedCheckpoint(guest);
	guest.put(3, 1);
	assert.equal(pair.save(store, {}).epoch, 1);
	const restored = pair.load(store, { globals: {} });
	assert.equal(restored?.epoch, 1);
});
