import assert from 'node:assert/strict';
import { test } from 'vitest';
import {
	captureHandles,
	captureStreams,
	fdTableProblems,
	GLOBAL_HANDLE_NAME,
	replayHandles,
	replayStreams,
	type HandleIndex,
	type StreamFS
} from '../../../src/memory/host-state.ts';

// an emscripten-shaped descriptor table: 0 to 2 are stdio, a path is opened at the lowest free fd
function fakeFS(paths: Record<string, number> = {}): StreamFS & { opened: string[] } {
	const stdio = (fd: number) => ({ fd, path: `/dev/std${fd}`, flags: 0, position: 0 });
	const streams: StreamFS['streams'] = [stdio(0), stdio(1), stdio(2)];
	const opened: string[] = [];
	const fs: StreamFS & { opened: string[] } = {
		streams,
		opened,
		open(path, flags) {
			if (!(path in paths)) throw new Error(`no such file ${path}`);
			let fd = 0;
			while (streams[fd]) fd++;
			const stream = {
				fd,
				path,
				flags: Number(flags),
				position: 0,
				node: { mode: paths[path]! }
			};
			streams[fd] = stream;
			opened.push(path);
			return stream;
		},
		isDir: (mode) => mode === 16877
	};
	return fs;
}

test('captureStreams records every descriptor above stdio and skips holes', () => {
	const fs = fakeFS({ '/a': 33206, '/d': 16877, '/b': 33206 });
	fs.open('/a', 0);
	fs.open('/d', 0);
	fs.open('/b', 2).position = 9;
	fs.streams[5]!.node = { id: 7, mode: 33206 };
	const records = captureStreams(fs);
	assert.deepEqual(
		records.map((r) => [r.fd, r.path, r.position, r.isDir]),
		[
			[3, '/a', 0, false],
			[4, '/d', 0, true],
			[5, '/b', 9, false]
		]
	);
	assert.equal(records[2]?.nodeId, 7);
	fs.streams[4] = null;
	assert.deepEqual(
		captureStreams(fs).map((r) => r.fd),
		[3, 5]
	);
});

test('replayStreams reopens each descriptor at its recorded fd and restores its position', () => {
	const fs = fakeFS({ '/x': 33206, '/y': 33206 });
	const result = replayStreams(fs, [
		{ fd: 5, path: '/y', flags: 0, position: 12 },
		{ fd: 3, path: '/x', flags: 0, position: 4 }
	]);
	assert.deepEqual(result.failed, []);
	assert.equal(fs.streams[5]?.path, '/y');
	assert.equal(fs.streams[5]?.position, 12);
	assert.equal(fs.streams[3]?.path, '/x');
	assert.equal(fs.streams[3]?.fd, 3);
});

test('replayStreams returns a failed open instead of throwing', () => {
	const fs = fakeFS({ '/x': 33206 });
	const result = replayStreams(fs, [{ fd: 3, path: '/missing', flags: 0, position: 0 }]);
	assert.equal(result.replayed.length, 0);
	assert.equal(result.failed.length, 1);
	assert.match(result.failed[0]!.error, /no such file/);
});

test('fdTableProblems reports every problem at once and stays quiet for an empty snapshot', () => {
	assert.deepEqual(fdTableProblems([], [{ fd: 3, path: '/x' }], ['/dev/urandom']), []);
	const snapshot = [
		{ fd: 3, path: '/a' },
		{ fd: 4, path: '/b' },
		{ fd: 5, path: '/c' }
	];
	const live = [
		{ fd: 3, path: '/a' },
		{ fd: 4, path: '/other' }
	];
	const problems = fdTableProblems(snapshot, live, ['/dev/urandom']);
	assert.deepEqual(problems, [
		'fd 4 is /other, snapshot had /b',
		'fd 5 (/c) is not open',
		'snapshot has 3 descriptors but no /dev/urandom, so it was not captured from a live runtime'
	]);
});

test('fdTableProblems names a tell path only when the caller asks for one', () => {
	const snapshot = [{ fd: 3, path: '/a' }];
	assert.deepEqual(fdTableProblems(snapshot, snapshot), []);
	assert.equal(fdTableProblems(snapshot, snapshot, ['/dev/urandom']).length, 1);
});

function handleIndex(): HandleIndex & { table: Map<number, object> } {
	const table = new Map<number, object>();
	const byObject = new WeakMap<object, number>();
	return {
		table,
		id: 0,
		byObject: {
			set(key, id) {
				byObject.set(key, id);
				return this;
			}
		},
		byInteger: {
			set(id, value) {
				table.set(id, value);
				return this;
			},
			[Symbol.iterator]: () => table.entries()
		}
	};
}

test('captureHandles names each object by its lookup key and refuses what has no name', () => {
	const host = { hostFetch: () => 1, hostState: { n: 1 } };
	const stranger = { private: true };
	const index = handleIndex();
	index.byInteger.set(1, host.hostFetch);
	index.byInteger.set(2, host.hostState);
	index.byInteger.set(3, stranger);
	const root = { root: true };
	index.byInteger.set(4, root);
	const captured = captureHandles(index, host, root);
	assert.deepEqual(captured.handles, [
		{ id: 1, name: 'hostFetch' },
		{ id: 2, name: 'hostState' },
		{ id: 4, name: GLOBAL_HANDLE_NAME }
	]);
	assert.deepEqual(captured.unnameable, [{ id: 3, kind: 'object Object' }]);
});

test('captureHandles skips a key whose getter throws and keeps the rest of the table', () => {
	const lookup = {
		get broken(): never {
			throw new Error('nope');
		},
		ok: () => 2
	};
	const index = handleIndex();
	index.byInteger.set(1, lookup.ok);
	assert.deepEqual(captureHandles(index, lookup).handles, [{ id: 1, name: 'ok' }]);
});

test('replayHandles restores each id, raises the next id, and names what did not resolve', () => {
	const host = { hostFetch: () => 1 };
	const index = handleIndex();
	index.id = 0;
	const result = replayHandles(
		index,
		host,
		[
			{ id: 9, name: 'hostFetch' },
			{ id: 2, name: 'missing' }
		],
		{}
	);
	assert.deepEqual(result.replayed, [{ id: 9, name: 'hostFetch' }]);
	assert.equal(result.failed.length, 1);
	assert.equal(result.failed[0]!.name, 'missing');
	assert.equal(index.table.get(9), host.hostFetch);
	assert.equal(result.nextId, 9);
});

test('replayHandles resolves the global handle to the root it was given', () => {
	const root = { r: 1 };
	const index = handleIndex();
	const result = replayHandles(index, {}, [{ id: 1, name: GLOBAL_HANDLE_NAME }], root);
	assert.deepEqual(result.failed, []);
	assert.equal(index.table.get(1), root);
});

test('replayHandles with no handle table refuses every handle', () => {
	const result = replayHandles(undefined, {}, [{ id: 1, name: 'x' }]);
	assert.equal(result.failed.length, 1);
	assert.equal(result.replayed.length, 0);
});
