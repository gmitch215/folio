/** One open descriptor, in the form a restore needs it. `fd` and `position` both matter. */
export type StreamRecord = {
	fd: number;
	path: string;
	flags: number;
	position: number;
	seekable?: boolean;
	nodeId?: number | null;
	isDir?: boolean;
};

/** The emscripten FS surface that capture and replay touch, and nothing wider. */
export interface StreamFS {
	streams: Array<{
		fd: number;
		path: string;
		flags: number;
		position: number;
		seekable?: boolean;
		node?: { id?: number; mode: number } | null;
	} | null>;
	open(
		path: string,
		flags: number | string
	): {
		fd: number;
		path: string;
		flags: number;
		position: number;
	};
	isDir(mode: number): boolean;
}

/** A descriptor in a snapshot or a live table. */
export type FdEntry = { fd: number; path: string };

/**
 * Compares a live descriptor table with the snapshot's and returns every problem at once. A
 * snapshot with no descriptors has nothing to compare. Each path in `tellPaths` must be open in any
 * snapshot that has descriptors, because a capture from a live runtime always opens it.
 */
export function fdTableProblems(
	snapshot: FdEntry[],
	live: FdEntry[],
	tellPaths: readonly string[] = []
): string[] {
	const problems: string[] = [];
	if (snapshot.length === 0) return problems;
	const liveByFd = new Map(live.map((e) => [e.fd, e]));
	for (const want of snapshot) {
		const got = liveByFd.get(want.fd);
		if (!got) {
			problems.push(`fd ${want.fd} (${want.path}) is not open`);
			continue;
		}
		// the heap holds the fd number, so a matching path at another number still breaks
		if (got.path !== want.path)
			problems.push(`fd ${want.fd} is ${got.path}, snapshot had ${want.path}`);
	}
	for (const tell of tellPaths) {
		if (!snapshot.some((e) => e.path === tell))
			problems.push(
				`snapshot has ${snapshot.length} descriptors but no ${tell}, so it was not captured from a live runtime`
			);
	}
	return problems;
}

/**
 * Every open descriptor above stdio. Starts at 3, because emscripten opens 0 to 2 for every
 * instance.
 */
export function captureStreams(FS: StreamFS): StreamRecord[] {
	const out: StreamRecord[] = [];
	for (let fd = 3; fd < FS.streams.length; fd++) {
		const s = FS.streams[fd];
		if (!s) continue;
		out.push({
			fd,
			path: s.path,
			flags: s.flags,
			position: s.position,
			seekable: s.seekable,
			nodeId: s.node?.id ?? null,
			isDir: s.node ? FS.isDir(s.node.mode) : false
		});
	}
	return out;
}

/** What a replay did, per descriptor, so a partial failure names itself. */
export type ReplayResult = {
	replayed: Array<{ fd: number; path: string; position: number }>;
	failed: Array<{ fd: number; path: string; error: string }>;
};

/**
 * Reopens each captured descriptor at the same fd number. `FS.open()` returns the next free number,
 * so the stream is moved and the vacated slot nulled. Failures are returned, not thrown, so the
 * caller can refuse the restore before any memory is written.
 */
export function replayStreams(FS: StreamFS, streams: StreamRecord[]): ReplayResult {
	const out: ReplayResult = { replayed: [], failed: [] };
	for (const s of streams) {
		try {
			const stream = FS.open(s.path, s.flags);
			if (stream.fd !== s.fd) {
				FS.streams[s.fd] = stream;
				FS.streams[stream.fd] = null;
				stream.fd = s.fd;
			}
			stream.position = s.position;
			out.replayed.push({ fd: s.fd, path: s.path, position: s.position });
		} catch (e) {
			out.failed.push({
				fd: s.fd,
				path: s.path,
				error: e instanceof Error ? e.message : String(e)
			});
		}
	}
	return out;
}

/** One host handle, recorded by the name it resolves to in a fresh runtime, not by its object. */
export type HandleRecord = { id: number; name: string };

/** The name recorded for the global object, which is not a key of the lookup. */
export const GLOBAL_HANDLE_NAME = '@globalThis';

/**
 * The handle table surface that capture and replay touch. `byInteger` iterates `[id, object]`,
 * `byObject` maps an object to its id, and `id` is the last id issued. `id` must be written on
 * replay, or the next `add()` reissues an id the heap already owns.
 */
export interface HandleIndex {
	byObject: { set(key: object, id: number): unknown };
	byInteger: {
		set(id: number, value: object): unknown;
		[Symbol.iterator](): Iterator<[number, object]>;
	};
	id: number;
}

/** What a capture found, split into what can be restored and what cannot. */
export type HandleCapture = {
	handles: HandleRecord[];
	/** handles whose object has no name in a fresh runtime; a restore must refuse on these */
	unnameable: Array<{ id: number; kind: string }>;
};

/** What a handle replay did, per handle. */
export type HandleReplayResult = {
	replayed: HandleRecord[];
	failed: Array<{ id: number; name: string; error: string }>;
	/** the highest id now issued, so a later `add()` cannot alias a restored handle */
	nextId: number;
};

function describeValue(value: unknown): string {
	if (typeof value === 'function') return `function ${value.name || '(anonymous)'}`;
	if (value === null) return 'null';
	if (typeof value !== 'object') return typeof value;
	const ctor = (value as { constructor?: { name?: string } }).constructor;
	return `object ${ctor?.name ?? '(no constructor)'}`;
}

/**
 * Records a handle table as names. Each object is named by the first key of `lookup` that holds
 * it, or by `root` (default `globalThis`). A glue that wraps host functions passes the wrappers in
 * `lookup`, because the heap holds the wrapper and the wrapper is what must resolve.
 */
export function captureHandles(
	index: HandleIndex | undefined,
	lookup: Record<string, unknown>,
	root: unknown = globalThis
): HandleCapture {
	const out: HandleCapture = { handles: [], unnameable: [] };
	if (!index) return out;
	const names = new Map<unknown, string>();
	names.set(root, GLOBAL_HANDLE_NAME);
	for (const key of Object.keys(lookup)) {
		let value: unknown;
		try {
			value = lookup[key];
		} catch {
			continue;
		}
		const holdable =
			typeof value === 'function' || (typeof value === 'object' && value !== null);
		if (holdable && !names.has(value)) names.set(value, key);
	}
	for (const [id, obj] of index.byInteger) {
		const name = names.get(obj);
		if (name === undefined) out.unnameable.push({ id: Number(id), kind: describeValue(obj) });
		else out.handles.push({ id: Number(id), name });
	}
	out.handles.sort((a, b) => a.id - b.id);
	out.unnameable.sort((a, b) => a.id - b.id);
	return out;
}

/**
 * Registers each captured handle at its recorded id, in ascending order, and raises `index.id` to
 * the highest one. A handle whose name does not resolve is reported in `failed`, and the caller
 * refuses the restore before it writes memory.
 */
export function replayHandles(
	index: HandleIndex | undefined,
	lookup: Record<string, unknown>,
	handles: HandleRecord[],
	root: unknown = globalThis
): HandleReplayResult {
	const out: HandleReplayResult = { replayed: [], failed: [], nextId: index?.id ?? 0 };
	if (!index) {
		for (const h of handles)
			out.failed.push({ id: h.id, name: h.name, error: 'no handle table on this runtime' });
		return out;
	}
	for (const h of [...handles].sort((a, b) => a.id - b.id)) {
		let value: unknown;
		try {
			value = h.name === GLOBAL_HANDLE_NAME ? root : lookup[h.name];
		} catch (e) {
			out.failed.push({
				id: h.id,
				name: h.name,
				error: e instanceof Error ? e.message : String(e)
			});
			continue;
		}
		if (typeof value !== 'function' && (typeof value !== 'object' || value === null)) {
			out.failed.push({
				id: h.id,
				name: h.name,
				error: `resolves to ${describeValue(value)}, which cannot hold a handle`
			});
			continue;
		}
		try {
			index.byInteger.set(h.id, value as object);
			index.byObject.set(value as object, h.id);
			if (index.id < h.id) index.id = h.id;
			out.replayed.push(h);
		} catch (e) {
			out.failed.push({
				id: h.id,
				name: h.name,
				error: e instanceof Error ? e.message : String(e)
			});
		}
	}
	out.nextId = index.id;
	return out;
}
