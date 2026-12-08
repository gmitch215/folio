import assert from 'node:assert/strict';
import { DatabaseSync } from 'node:sqlite';
import { expect, test } from 'vitest';
import {
	derivedCodec,
	derivedStore,
	memoryDerivedCheckpointStore,
	sqlDerivedCheckpointStore,
	type DerivedCheckpointStore
} from '../../../src/derived/checkpoint.ts';
import { codecBase64 } from '../../../src/derived/codec-module.ts';
import { createPageCodec } from '../../../src/derived/codec.ts';
import {
	CheckpointError,
	loadCheckpoint,
	memoryCheckpointStore,
	saveCheckpoint,
	type SqlStorage
} from '../../../src/memory/continuation.ts';

const PAGE = 65536;

function rng(seed: number): () => number {
	let s = seed >>> 0;
	return () => {
		s = (Math.imul(s, 1664525) + 1013904223) >>> 0;
		return s;
	};
}

function sqlOver(db: DatabaseSync, hooks: { beforeManifest?: () => void } = {}): SqlStorage {
	return {
		exec(query: string, ...bindings: (string | number | null | ArrayBuffer)[]) {
			const args = bindings.map((v) => (v instanceof ArrayBuffer ? new Uint8Array(v) : v));
			if (/^\s*INSERT INTO \S*manifest/i.test(query)) hooks.beforeManifest?.();
			const statement = db.prepare(query);
			const rows = /^\s*SELECT/i.test(query)
				? (statement.all(...args) as Record<string, unknown>[])
				: [];
			if (!/^\s*SELECT/i.test(query)) statement.run(...args);
			return { toArray: () => rows };
		}
	} as unknown as SqlStorage;
}

// pages of structured words, some zero, some equal to the instantiate image
function image(pages: number): Uint8Array {
	const next = rng(11);
	const out = new Uint8Array(pages * PAGE);
	const view = new DataView(out.buffer);
	for (let p = 0; p < pages; p++) {
		if (p % 3 === 0) continue;
		for (let i = 0; i < PAGE / 8; i += 3)
			view.setBigUint64(p * PAGE + i * 8, BigInt(next() % 9000) << 2n, true);
	}
	return out;
}

function memoryWith(bytes: Uint8Array, maximum = 64): WebAssembly.Memory {
	const memory = new WebAssembly.Memory({ initial: bytes.length / PAGE, maximum });
	new Uint8Array(memory.buffer).set(bytes);
	return memory;
}

function mutate(memory: WebAssembly.Memory, next: () => number, edits: number): void {
	const view = new Uint8Array(memory.buffer);
	for (let i = 0; i < edits; i++) view[next() % view.length] = next() >>> 24;
}

function restore(store: DerivedCheckpointStore | ReturnType<typeof memoryCheckpointStore>) {
	const fresh = new WebAssembly.Memory({ initial: 1, maximum: 64 });
	loadCheckpoint(store, fresh);
	return new Uint8Array(fresh.buffer);
}

const flavours: [
	string,
	(options?: Parameters<typeof memoryDerivedCheckpointStore>[0]) => DerivedCheckpointStore
][] = [
	['memory', (o) => memoryDerivedCheckpointStore(o)],
	['sql', (o) => sqlDerivedCheckpointStore(sqlOver(new DatabaseSync(':memory:')), o)]
];

for (const [name, make] of flavours) {
	test(`${name}: twenty checkpoints restore exactly and compact the chain`, () => {
		const base = image(8);
		const memory = memoryWith(base);
		const store = make({ maxChain: 3, module: base });
		const next = rng(21);
		for (let epoch = 1; epoch <= 20; epoch++) {
			mutate(memory, next, 40);
			saveCheckpoint(store, memory);
			assert.deepEqual(restore(store), new Uint8Array(memory.buffer), `epoch ${epoch}`);
		}
		const stats = store.stats();
		assert.equal(stats.commits, 20);
		assert.ok(stats.compactions >= 4, `compactions ${stats.compactions}`);
		assert.ok(stats.rowsDeleted > 0);
	});

	test(`${name}: small edits write far fewer bytes than whole pages`, () => {
		const base = image(8);
		const memory = memoryWith(base);
		const store = make({ module: base });
		const next = rng(22);
		saveCheckpoint(store, memory);
		const first = store.stats().bytesWritten;
		for (let i = 0; i < 10; i++) {
			mutate(memory, next, 6);
			saveCheckpoint(store, memory);
		}
		const later = store.stats().bytesWritten - first;
		assert.ok(first < 8 * PAGE * 0.6, `first commit ${first}`);
		assert.ok(later < 10 * PAGE * 0.15, `ten edits wrote ${later}`);
	});

	test(`${name}: memory that grows between checkpoints restores exactly`, () => {
		const memory = memoryWith(image(4));
		const store = make({ maxChain: 4 });
		const next = rng(23);
		saveCheckpoint(store, memory);
		for (let step = 0; step < 6; step++) {
			memory.grow(2);
			mutate(memory, next, 50);
			saveCheckpoint(store, memory);
			assert.deepEqual(restore(store), new Uint8Array(memory.buffer));
		}
	});

	test(`${name}: groupPages of one gives one row per page`, () => {
		const memory = memoryWith(image(5));
		const store = make({ groupPages: 1, maxChain: 2 });
		const next = rng(24);
		for (let i = 0; i < 7; i++) {
			mutate(memory, next, 30);
			saveCheckpoint(store, memory);
		}
		assert.deepEqual(restore(store), new Uint8Array(memory.buffer));
	});

	test(`${name}: an epoch that does not advance is refused`, () => {
		const memory = memoryWith(image(2));
		const store = make();
		saveCheckpoint(store, memory);
		const latest = store.latest()!;
		expect(() => store.commit({ ...latest }, new Map())).toThrow(RangeError);
	});

	test(`${name}: results equal the plain store page for page`, () => {
		const memory = memoryWith(image(6));
		const derived = make({ maxChain: 2 });
		const plain = memoryCheckpointStore();
		const next = rng(25);
		for (let i = 0; i < 9; i++) {
			mutate(memory, next, 25);
			saveCheckpoint(derived, memory);
			saveCheckpoint(plain, memory);
		}
		assert.deepEqual(restore(derived), restore(plain));
		assert.equal(derived.latest()!.epoch, plain.latest()!.epoch);
	});
}

test('a failed commit leaves the previous checkpoint whole and the next commit succeeds', () => {
	const db = new DatabaseSync(':memory:');
	let fail = false;
	const store = sqlDerivedCheckpointStore(
		sqlOver(db, {
			beforeManifest() {
				if (fail) throw new Error('killed before the manifest');
			}
		}),
		{ maxChain: 2 }
	);
	const memory = memoryWith(image(6));
	const next = rng(26);
	saveCheckpoint(store, memory);
	const kept = new Uint8Array(memory.buffer).slice();
	mutate(memory, next, 80);
	fail = true;
	expect(() => saveCheckpoint(store, memory)).toThrow('killed');
	assert.deepEqual(restore(store), kept);
	fail = false;
	saveCheckpoint(store, memory);
	assert.deepEqual(restore(store), new Uint8Array(memory.buffer));
});

test('a new store over the same database continues the chain', () => {
	const db = new DatabaseSync(':memory:');
	const memory = memoryWith(image(6));
	const next = rng(27);
	const first = sqlDerivedCheckpointStore(sqlOver(db), { maxChain: 3 });
	saveCheckpoint(first, memory);
	mutate(memory, next, 30);
	saveCheckpoint(first, memory);
	const second = sqlDerivedCheckpointStore(sqlOver(db), { maxChain: 3 });
	mutate(memory, next, 30);
	saveCheckpoint(second, memory);
	assert.deepEqual(restore(second), new Uint8Array(memory.buffer));
	assert.equal(second.latest()!.epoch, 3);
});

test('rows per group stay bounded by maxChain', () => {
	const db = new DatabaseSync(':memory:');
	const store = sqlDerivedCheckpointStore(sqlOver(db), { maxChain: 3, groupPages: 4 });
	const memory = memoryWith(image(8));
	const next = rng(28);
	for (let i = 0; i < 30; i++) {
		mutate(memory, next, 40);
		saveCheckpoint(store, memory);
		const worst = db
			.prepare('SELECT MAX(n) AS m FROM (SELECT COUNT(*) AS n FROM derived_rows GROUP BY g)')
			.get() as { m: number };
		assert.ok(worst.m <= 4, `a group held ${worst.m} rows`);
	}
});

test('a damaged stored row is refused on load', () => {
	const db = new DatabaseSync(':memory:');
	const store = sqlDerivedCheckpointStore(sqlOver(db));
	const memory = memoryWith(image(4));
	saveCheckpoint(store, memory);
	const row = db.prepare('SELECT g, epoch, bytes FROM derived_rows LIMIT 1').get() as {
		g: number;
		epoch: number;
		bytes: Uint8Array;
	};
	const bad = row.bytes.slice();
	bad[bad.length - 5] = bad[bad.length - 5]! ^ 0xff;
	bad[bad.length - 6] = bad[bad.length - 6]! ^ 0xff;
	db.prepare('UPDATE derived_rows SET bytes = ? WHERE g = ? AND epoch = ?').run(
		bad,
		row.g,
		row.epoch
	);
	const fresh = new WebAssembly.Memory({ initial: 4, maximum: 64 });
	expect(() => loadCheckpoint(store, fresh)).toThrow(CheckpointError);
});

test('the parent cache serves repeat commits', () => {
	const memory = memoryWith(image(6));
	const store = memoryDerivedCheckpointStore({ cacheBytes: 8 * PAGE });
	const next = rng(29);
	saveCheckpoint(store, memory);
	for (let i = 0; i < 4; i++) {
		mutate(memory, next, 20);
		saveCheckpoint(store, memory);
	}
	assert.ok(store.stats().cacheHits > 0);
	assert.deepEqual(restore(store), new Uint8Array(memory.buffer));
});

test('option values are validated', () => {
	expect(() => memoryDerivedCheckpointStore({ groupPages: 0 })).toThrow(RangeError);
	expect(() => memoryDerivedCheckpointStore({ groupPages: 300 })).toThrow(RangeError);
	expect(() => memoryDerivedCheckpointStore({ maxChain: 0 })).toThrow(RangeError);
	expect(() =>
		sqlDerivedCheckpointStore(sqlOver(new DatabaseSync(':memory:')), { prefix: 'bad name' })
	).toThrow(TypeError);
});

test('a store that is only read decodes with the decoder module', async () => {
	const { createPageDecoder } = await import('../../../src/derived/codec.ts');
	const db = new DatabaseSync(':memory:');
	const writer = sqlDerivedCheckpointStore(sqlOver(db));
	const memory = memoryWith(image(4));
	saveCheckpoint(writer, memory);
	const reader = sqlDerivedCheckpointStore(sqlOver(db), { decoder: createPageDecoder() });
	assert.deepEqual(restore(reader), new Uint8Array(memory.buffer));
});

test('maxBloat rewrites a group once its deltas outweigh its keyframe', () => {
	const run = (maxBloat: number) => {
		const store = memoryDerivedCheckpointStore({ maxChain: 100, maxBloat });
		const memory = memoryWith(image(8));
		const next = rng(31);
		let held = 0;
		for (let i = 0; i < 12; i++) {
			mutate(memory, next, 3000);
			saveCheckpoint(store, memory);
			assert.deepEqual(restore(store), new Uint8Array(memory.buffer));
			held = Math.max(held, store.stats().rowsWritten - store.stats().rowsDeleted);
		}
		return { stats: store.stats(), held };
	};
	const tight = run(0.3);
	const loose = run(Infinity);
	assert.ok(tight.stats.compactions > 0);
	assert.equal(loose.stats.compactions, 0);
	assert.ok(tight.held < loose.held, `held ${tight.held} against ${loose.held}`);
});

test('maxBloat must be positive', () => {
	expect(() => memoryDerivedCheckpointStore({ maxBloat: 0 })).toThrow(RangeError);
	expect(() => memoryDerivedCheckpointStore({ maxBloat: -1 })).toThrow(RangeError);
});

for (const [name, make] of flavours) {
	test(`${name}: batched loads equal the default load and read through one reused buffer`, () => {
		const memory = memoryWith(image(9));
		const store = make({ maxChain: 3 });
		const next = rng(41);
		for (let epoch = 1; epoch <= 8; epoch++) {
			mutate(memory, next, 60);
			saveCheckpoint(store, memory);
		}
		const expected = new Uint8Array(memory.buffer);
		for (const batchPages of [1, 4, 100]) {
			const target = new WebAssembly.Memory({ initial: 1, maximum: 64 });
			loadCheckpoint(store, target, { batchPages });
			assert.deepEqual(new Uint8Array(target.buffer), expected, `batch ${batchPages}`);
		}
		const buffers = new Set<ArrayBufferLike>();
		const seen: number[] = [];
		store.readPages!(store.latest()!.epoch, [0, 1, 2, 3], (index, bytes) => {
			buffers.add(bytes.buffer);
			seen.push(index);
			assert.deepEqual(bytes, expected.subarray(index * PAGE, (index + 1) * PAGE));
		});
		assert.deepEqual(seen, [0, 1, 2, 3]);
		assert.equal(buffers.size, 1);
	});

	test(`${name}: the store declares copiesPages unless a parent cache keeps the pages`, () => {
		assert.equal(make().copiesPages, true);
		assert.equal(make({ cacheBytes: 8 * PAGE }).copiesPages, false);
	});

	test(`${name}: saves with and without the cache survive writes to the live memory`, () => {
		for (const options of [{}, { cacheBytes: 8 * PAGE }]) {
			const memory = memoryWith(image(6));
			const store = make(options);
			const next = rng(42);
			saveCheckpoint(store, memory);
			mutate(memory, next, 30);
			saveCheckpoint(store, memory);
			const kept = new Uint8Array(memory.buffer).slice();
			new Uint8Array(memory.buffer).fill(0xee);
			assert.deepEqual(restore(store), kept, JSON.stringify(options));
		}
	});

	test(`${name}: clear() empties the store, the cache and latest()`, () => {
		const memory = memoryWith(image(5));
		const store = make({ cacheBytes: 8 * PAGE });
		saveCheckpoint(store, memory);
		saveCheckpoint(store, memory);
		store.clear();
		assert.equal(store.latest(), undefined);
		assert.equal(loadCheckpoint(store, new WebAssembly.Memory({ initial: 1 })), undefined);
		const next = rng(43);
		mutate(memory, next, 20);
		const again = saveCheckpoint(store, memory);
		assert.equal(again.epoch, 1);
		assert.deepEqual(restore(store), new Uint8Array(memory.buffer));
	});

	test(`${name}: identity round trips and a mismatch names the key`, () => {
		const memory = memoryWith(image(3));
		const store = make();
		saveCheckpoint(store, memory, { identity: { binary: 'a', driver: 'b' } });
		const target = () => new WebAssembly.Memory({ initial: 1, maximum: 64 });
		assert.ok(loadCheckpoint(store, target(), { identity: { binary: 'a', driver: 'b' } }));
		assert.throws(
			() => loadCheckpoint(store, target(), { identity: { binary: 'a', driver: 'c' } }),
			(error: unknown) =>
				error instanceof CheckpointError &&
				error.code === 'identity' &&
				/driver/.test(error.message)
		);
		assert.throws(
			() => loadCheckpoint(store, target(), { expectEpoch: 2 }),
			(error: unknown) => error instanceof CheckpointError && error.code === 'epoch'
		);
	});
}

test('a SQL derived store reports stored bytes and rows that match what it inserted', () => {
	const db = new DatabaseSync(':memory:');
	const store = sqlDerivedCheckpointStore(sqlOver(db));
	const memory = memoryWith(image(20));
	const next = rng(44);
	for (let i = 0; i < 3; i++) {
		mutate(memory, next, 80);
		const saved = saveCheckpoint(store, memory);
		const inserted = db
			.prepare(
				'SELECT COUNT(*) AS n, COALESCE(SUM(LENGTH(bytes)), 0) AS bytes FROM derived_rows WHERE epoch = ?'
			)
			.get(saved.epoch) as { n: number; bytes: number };
		assert.equal(saved.rowsWritten, inserted.n + 1);
		assert.equal(saved.storedBytes, inserted.bytes + 20 * 2 * 4);
		assert.ok(saved.phases.commitMs >= 0);
	}
	assert.equal(saveCheckpoint(memoryDerivedCheckpointStore(), memory).rowsWritten! > 0, true);
});

test('a SQL derived store clear() deletes its rows and manifests', () => {
	const db = new DatabaseSync(':memory:');
	const store = sqlDerivedCheckpointStore(sqlOver(db));
	saveCheckpoint(store, memoryWith(image(4)));
	store.clear();
	for (const table of ['derived_rows', 'derived_manifest'])
		assert.equal(
			(db.prepare(`SELECT COUNT(*) AS n FROM ${table}`).get() as { n: number }).n,
			0
		);
});

const compiledCodec = () => new WebAssembly.Module(Buffer.from(codecBase64, 'base64'));

test('derivedCodec makes one codec per module and shares it', () => {
	const one = compiledCodec();
	const other = compiledCodec();
	assert.equal(derivedCodec(one), derivedCodec(one));
	assert.notEqual(derivedCodec(one), derivedCodec(other));
	assert.equal(derivedCodec(), derivedCodec());
	assert.equal(derivedCodec(one).pageBytes, 4096);
});

test('derivedStore opens a SQL derived store over the shared codec', () => {
	const db = new DatabaseSync(':memory:');
	const codecModule = compiledCodec();
	const memory = memoryWith(image(5));
	const first = derivedStore(sqlOver(db), { codecModule, maxChain: 3 });
	const next = rng(51);
	saveCheckpoint(first, memory);
	mutate(memory, next, 40);
	saveCheckpoint(first, memory);
	// a second store in the same isolate reads what the first wrote
	const second = derivedStore(sqlOver(db), { codecModule, maxChain: 3 });
	assert.deepEqual(restore(second), new Uint8Array(memory.buffer));
	assert.equal(second.latest()!.epoch, 2);
	// without a module the embedded codec is used, and an explicit codec wins
	assert.deepEqual(restore(derivedStore(sqlOver(db))), new Uint8Array(memory.buffer));
	const own = createPageCodec(codecModule);
	const custom = derivedStore(sqlOver(new DatabaseSync(':memory:')), {
		codecModule,
		codec: own
	});
	saveCheckpoint(custom, memory);
	assert.deepEqual(restore(custom), new Uint8Array(memory.buffer));
});

test('a save at maxStoredBytes succeeds, and one over it throws budget before any row is written', () => {
	const small = memoryWith(new Uint8Array(PAGE).fill(7));
	const big = memoryWith(image(20));
	const smallBytes = saveCheckpoint(memoryDerivedCheckpointStore(), small).storedBytes!;
	assert.ok(smallBytes > 16);
	const after = memoryDerivedCheckpointStore();
	saveCheckpoint(after, small);
	const bigBytes = saveCheckpoint(after, big).storedBytes!;
	assert.ok(bigBytes > smallBytes);
	const store = memoryDerivedCheckpointStore({ maxStoredBytes: smallBytes });
	assert.equal(saveCheckpoint(store, small).storedBytes, smallBytes);
	assert.throws(
		() => saveCheckpoint(store, big),
		(error: unknown) =>
			error instanceof CheckpointError &&
			error.code === 'budget' &&
			error.message.includes(`${bigBytes} bytes`) &&
			error.message.includes(`${smallBytes} byte limit`)
	);
	assert.equal(store.latest()?.epoch, 1);
	assert.deepEqual(restore(store), new Uint8Array(small.buffer));
});

test('a SQL derived save over the budget writes no row and leaves the previous checkpoint whole', () => {
	const db = new DatabaseSync(':memory:');
	const small = memoryWith(image(1));
	const big = memoryWith(image(20));
	const smallBytes = saveCheckpoint(memoryDerivedCheckpointStore(), small).storedBytes!;
	const store = sqlDerivedCheckpointStore(sqlOver(db), { maxStoredBytes: smallBytes });
	saveCheckpoint(store, small);
	const count = () =>
		(db.prepare('SELECT COUNT(*) AS n FROM derived_rows').get() as { n: number }).n;
	const before = count();
	assert.throws(() => saveCheckpoint(store, big), CheckpointError);
	assert.equal(count(), before);
	assert.equal(store.latest()?.epoch, 1);
	assert.deepEqual(restore(store), new Uint8Array(small.buffer));
});

test('a derived manifest table from before identity gains the column and still loads', () => {
	const db = new DatabaseSync(':memory:');
	const memory = memoryWith(image(3));
	saveCheckpoint(sqlDerivedCheckpointStore(sqlOver(db)), memory);
	db.exec('ALTER TABLE derived_manifest DROP COLUMN identity');
	const reopened = sqlDerivedCheckpointStore(sqlOver(db));
	assert.deepEqual(restore(reopened), new Uint8Array(memory.buffer));
	assert.throws(
		() =>
			loadCheckpoint(reopened, new WebAssembly.Memory({ initial: 1 }), {
				identity: { a: 'b' }
			}),
		(error: unknown) => error instanceof CheckpointError && error.code === 'identity'
	);
});
