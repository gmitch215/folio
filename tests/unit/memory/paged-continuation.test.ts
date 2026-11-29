import assert from 'node:assert/strict';
import { expect, test } from 'vitest';
import {
	CheckpointError,
	hashPages,
	memoryCheckpointStore,
	type CheckpointStore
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
