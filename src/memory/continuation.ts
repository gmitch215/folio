import type { GlobalValue } from './bake.ts';
import { pageBytes } from './pages.ts';

/** The subset of a Durable Object SQL handle this module uses. */
export interface SqlStorage {
	exec(
		query: string,
		...bindings: (string | number | null | ArrayBuffer)[]
	): {
		toArray(): Record<string, unknown>[];
	};
}

/** The subset of a Durable Object storage handle this module uses. */
export interface DurableObjectStorage {
	readonly sql: SqlStorage;
	transactionSync<T>(closure: () => T): T;
	sync(): Promise<void>;
	setAlarm(scheduledTime: number | Date): Promise<void>;
}

/** The platform CPU warning, read from the `__instance_signal` word of a guest. */
export interface CpuSignal {
	/** Byte address of the u32 word in the guest memory. */
	readonly address: number;
	/** True when the word is nonzero. */
	readonly raised: boolean;
	/** Writes 0 to the word. */
	clear(): void;
}

/** The CPU warning of an instance, or undefined when it does not export `__instance_signal`. */
export function cpuSignal(
	instance: WebAssembly.Instance,
	memory?: WebAssembly.Memory
): CpuSignal | undefined {
	const exported = instance.exports.__instance_signal;
	if (!(exported instanceof WebAssembly.Global)) return undefined;
	const target = memory ?? instance.exports.memory;
	if (!(target instanceof WebAssembly.Memory))
		throw new TypeError('cpuSignal needs the memory the instance uses');
	const address = exported.value as number;
	if (!Number.isInteger(address) || address < 0 || address + 4 > target.buffer.byteLength)
		throw new RangeError(`__instance_signal ${address} lies outside the memory`);
	const word = () => new DataView(target.buffer, address, 4);
	return {
		address,
		get raised() {
			return word().getUint32(0, true) !== 0;
		},
		clear() {
			word().setUint32(0, 0, true);
		}
	};
}

const seedHi = 0x243f6a88;
const seedLo = 0x85a308d3;
const primeHi = 0x9e3779b9;
const primeLo = 0x7f4a7c15;
const pageWords = pageBytes / 4;

// high 32 bits of a uint32 times a uint32, from 16-bit halves
function mulHigh(a: number, b: number): number {
	const a0 = a & 0xffff;
	const a1 = a >>> 16;
	const b0 = b & 0xffff;
	const b1 = b >>> 16;
	const p01 = a0 * b1;
	const p10 = a1 * b0;
	const mid = ((a0 * b0) >>> 16) + (p01 & 0xffff) + (p10 & 0xffff);
	return a1 * b1 + (p01 >>> 16) + (p10 >>> 16) + (mid >>> 16);
}

function wordsOf(bytes: Uint8Array): Uint32Array {
	if (bytes.byteOffset % 4 === 0)
		return new Uint32Array(bytes.buffer, bytes.byteOffset, bytes.length / 4);
	return new Uint32Array(bytes.slice().buffer);
}

/**
 * Hashes each 64 KiB page into two u32 words (low, high). A change detector, not a security hash;
 * the words are read little-endian, as every supported host is.
 */
export function hashPages(memory: WebAssembly.Memory | Uint8Array): Uint32Array {
	const bytes = memory instanceof WebAssembly.Memory ? new Uint8Array(memory.buffer) : memory;
	if (bytes.length % pageBytes)
		throw new RangeError(`hashPages needs whole ${pageBytes} byte pages, got ${bytes.length}`);
	const words = wordsOf(bytes);
	const pages = bytes.length / pageBytes;
	const out = new Uint32Array(pages * 2);
	for (let page = 0; page < pages; page++) {
		let hi = seedHi;
		let lo = seedLo;
		for (let w = page * pageWords; w < (page + 1) * pageWords; w += 2) {
			lo ^= words[w]!;
			hi ^= words[w + 1]!;
			// (hi:lo) * prime mod 2^64, then h ^= h >>> 32
			const productLo = Math.imul(lo, primeLo);
			const productHi =
				(mulHigh(lo >>> 0, primeLo) + Math.imul(lo, primeHi) + Math.imul(hi, primeLo)) >>>
				0;
			lo = productLo ^ productHi;
			hi = productHi;
		}
		out[page * 2] = lo;
		out[page * 2 + 1] = hi;
	}
	return out;
}

/** Page indexes whose hash differs from the previous checkpoint, or all pages when there is none. */
export function changedPages(current: Uint32Array, previous: Uint32Array | undefined): number[] {
	if (current.length % 2 || (previous && previous.length % 2))
		throw new RangeError('page hashes come in pairs of words');
	const pages = current.length / 2;
	const known = previous ? previous.length / 2 : 0;
	const changed: number[] = [];
	for (let page = 0; page < pages; page++) {
		if (
			page >= known ||
			current[page * 2] !== previous![page * 2] ||
			current[page * 2 + 1] !== previous![page * 2 + 1]
		)
			changed.push(page);
	}
	return changed;
}

/** One committed checkpoint. */
export interface CheckpointManifest {
	epoch: number;
	byteLength: number;
	hashes: Uint32Array;
	globals: Record<string, number | bigint>;
	state?: string;
	/** Named parts the caller saved with the checkpoint; see `SaveOptions.identity`. */
	identity?: Record<string, string>;
}

/** What a store reports about one commit, when it can. */
export interface CommitReport {
	/** Bytes of blob data bound to the rows the commit inserted. */
	storedBytes: number;
	/** Rows the commit inserted, the manifest row included. */
	rowsWritten: number;
}

/**
 * Storage behind a checkpoint. `commit` is all or nothing; `pages` returns the newest copy at or
 * below `epoch`. `flush`, when the store has one, resolves once every earlier write survives a
 * killed invocation.
 */
export interface CheckpointStore {
	latest(): CheckpointManifest | undefined;
	pages(epoch: number, indexes: number[]): Map<number, Uint8Array>;
	/** May return a {@link CommitReport}; `saveCheckpoint` passes it on. */
	commit(manifest: CheckpointManifest, pages: Map<number, Uint8Array>): CommitReport | void;
	flush?(): Promise<void>;
	/**
	 * True when `commit` copies every page it is given before it returns and keeps no reference to
	 * one. `saveCheckpoint` then passes views of the live memory and skips a copy of each changed
	 * page. A store that keeps the bytes it receives leaves this unset.
	 */
	readonly copiesPages?: boolean;
	/**
	 * Calls `visit(index, bytes)` for each page of `indexes` that has a copy at or below `epoch`, in
	 * the order given. `bytes` is valid only during the call and may be a buffer the store reuses.
	 * Pages with no copy are skipped.
	 */
	readPages?(
		epoch: number,
		indexes: number[],
		visit: (index: number, bytes: Uint8Array) => void
	): void;
	/** Deletes every checkpoint row this store wrote, so `latest()` returns undefined. */
	clear?(): void;
}

/**
 * A checkpoint that cannot be loaded: a `hash`, `size`, `global` or `manifest` mismatch, an
 * `identity` that differs from the caller's, or an `epoch` other than the one expected. A `budget`
 * code is a save refused before it writes, because it would store more than the store's byte limit.
 */
export class CheckpointError extends Error {
	readonly code: 'hash' | 'size' | 'global' | 'manifest' | 'identity' | 'epoch' | 'budget';

	constructor(
		code: 'hash' | 'size' | 'global' | 'manifest' | 'identity' | 'epoch' | 'budget',
		detail: string
	) {
		super(`checkpoint refused (${code}): ${detail}`);
		this.name = 'CheckpointError';
		this.code = code;
	}
}

/** In-process store for tests and Node. Keeps the newest copy of each page. */
export function memoryCheckpointStore(): CheckpointStore {
	let latest: CheckpointManifest | undefined;
	const copies = new Map<number, { epoch: number; bytes: Uint8Array }>();
	return {
		latest: () => latest,
		clear() {
			latest = undefined;
			copies.clear();
		},
		readPages(epoch, indexes, visit) {
			for (const index of indexes) {
				const copy = copies.get(index);
				if (copy && copy.epoch <= epoch) visit(index, copy.bytes);
			}
		},
		pages(epoch, indexes) {
			const found = new Map<number, Uint8Array>();
			for (const index of indexes) {
				const copy = copies.get(index);
				if (copy && copy.epoch <= epoch) found.set(index, copy.bytes);
			}
			return found;
		},
		commit(manifest, pages) {
			if (latest && manifest.epoch <= latest.epoch)
				throw new RangeError(
					`checkpoint epoch ${manifest.epoch} does not follow ${latest.epoch}`
				);
			for (const [index, bytes] of pages) {
				if (bytes.length !== pageBytes)
					throw new RangeError('page bytes must be 65,536 long');
				copies.set(index, { epoch: manifest.epoch, bytes });
			}
			latest = manifest;
		}
	};
}

interface SqlStoreOptions {
	prefix?: string;
	groupPages?: number;
	/** Becomes the store's `flush`; pass `() => storage.sync()` inside a Durable Object. */
	sync?: () => Promise<void>;
}

type Row = Record<string, unknown>;

const blob = (value: unknown) =>
	value instanceof Uint8Array ? value : new Uint8Array(value as ArrayBuffer);

function encodeGlobals(globals: Record<string, number | bigint>): string {
	return JSON.stringify(
		Object.entries(globals).map(([name, value]) => [name, typeof value, String(value)])
	);
}

function decodeGlobals(text: string): Record<string, number | bigint> {
	const out: Record<string, number | bigint> = {};
	for (const [name, kind, value] of JSON.parse(text) as [string, string, string][])
		out[name] = kind === 'bigint' ? BigInt(value) : Number(value);
	return out;
}

// the commit writes group rows, then the manifest, then prunes; any prefix of that leaves the
// previous manifest whole, so the store needs no transaction of its own
function openSqlStore(sql: SqlStorage, options: SqlStoreOptions = {}, guard?: () => void) {
	const prefix = options.prefix ?? 'continuation_';
	if (!/^[A-Za-z_][A-Za-z0-9_]*$/.test(prefix))
		throw new TypeError('prefix must be a SQL identifier');
	const groupPages = options.groupPages ?? 16;
	if (!Number.isInteger(groupPages) || groupPages < 1)
		throw new RangeError('groupPages must be a positive integer');
	const groupBytes = groupPages * pageBytes;
	const groups = `${prefix}groups`;
	const manifests = `${prefix}manifest`;
	const run = (query: string, ...bindings: (string | number | null | ArrayBuffer)[]): Row[] =>
		sql.exec(query, ...bindings).toArray();

	run(
		`CREATE TABLE IF NOT EXISTS ${groups} (g INTEGER NOT NULL, epoch INTEGER NOT NULL, bytes BLOB NOT NULL, PRIMARY KEY (g, epoch))`
	);
	run(
		`CREATE TABLE IF NOT EXISTS ${manifests} (epoch INTEGER PRIMARY KEY, byte_length INTEGER NOT NULL, hashes BLOB NOT NULL, globals TEXT NOT NULL, state TEXT)`
	);
	// a table made before identity existed gets the column once
	try {
		run(`SELECT identity FROM ${manifests} LIMIT 0`);
	} catch {
		run(`ALTER TABLE ${manifests} ADD COLUMN identity TEXT`);
	}

	const rowAt = (g: number, epoch: number): Uint8Array | undefined => {
		const row = run(
			`SELECT bytes FROM ${groups} WHERE g = ? AND epoch <= ? ORDER BY epoch DESC LIMIT 1`,
			g,
			epoch
		)[0];
		return row ? blob(row.bytes) : undefined;
	};
	const latestRow = () => run(`SELECT * FROM ${manifests} ORDER BY epoch DESC LIMIT 1`)[0];

	return {
		...(options.sync ? { flush: options.sync } : {}),
		copiesPages: true,
		latest(): CheckpointManifest | undefined {
			const row = latestRow();
			if (!row) return undefined;
			return {
				epoch: Number(row.epoch),
				byteLength: Number(row.byte_length),
				hashes: new Uint32Array(blob(row.hashes).slice().buffer),
				globals: decodeGlobals(String(row.globals)),
				state: row.state === null ? undefined : String(row.state),
				...(row.identity === null || row.identity === undefined
					? {}
					: { identity: JSON.parse(String(row.identity)) as Record<string, string> })
			};
		},
		clear(): void {
			run(`DELETE FROM ${groups}`);
			run(`DELETE FROM ${manifests}`);
		},
		readPages(
			epoch: number,
			indexes: number[],
			visit: (index: number, bytes: Uint8Array) => void
		): void {
			let g = -1;
			let row: Uint8Array | undefined;
			for (const index of indexes) {
				const at = Math.floor(index / groupPages);
				if (at !== g) {
					g = at;
					row = rowAt(g, epoch);
				}
				if (!row) continue;
				const start = (index - g * groupPages) * pageBytes;
				visit(index, row.subarray(start, start + pageBytes));
			}
		},
		pages(epoch: number, indexes: number[]): Map<number, Uint8Array> {
			const found = new Map<number, Uint8Array>();
			const rows = new Map<number, Uint8Array | undefined>();
			for (const index of indexes) {
				const g = Math.floor(index / groupPages);
				if (!rows.has(g)) rows.set(g, rowAt(g, epoch));
				const row = rows.get(g);
				if (!row) continue;
				const at = (index - g * groupPages) * pageBytes;
				found.set(index, row.slice(at, at + pageBytes));
			}
			return found;
		},
		commit(manifest: CheckpointManifest, pages: Map<number, Uint8Array>): CommitReport {
			const head = latestRow();
			const last = head ? Number(head.epoch) : 0;
			if (manifest.epoch <= last)
				throw new RangeError(`checkpoint epoch ${manifest.epoch} does not follow ${last}`);
			const byGroup = new Map<number, [number, Uint8Array][]>();
			for (const [index, bytes] of pages) {
				if (bytes.length !== pageBytes)
					throw new RangeError('page bytes must be 65,536 long');
				const g = Math.floor(index / groupPages);
				byGroup.set(g, [...(byGroup.get(g) ?? []), [index, bytes]]);
			}
			run(`DELETE FROM ${groups} WHERE epoch > ?`, last);
			const changed = [...byGroup.keys()].sort((a, b) => a - b);
			for (const g of changed) {
				const row = new Uint8Array(groupBytes);
				const base = rowAt(g, last);
				if (base) row.set(base);
				for (const [index, bytes] of byGroup.get(g)!)
					row.set(bytes, (index - g * groupPages) * pageBytes);
				run(
					`INSERT INTO ${groups} (g, epoch, bytes) VALUES (?, ?, ?)`,
					g,
					manifest.epoch,
					row.buffer
				);
				guard?.();
			}
			const hashBytes = manifest.hashes.slice().buffer;
			run(
				`INSERT INTO ${manifests} (epoch, byte_length, hashes, globals, state, identity) VALUES (?, ?, ?, ?, ?, ?)`,
				manifest.epoch,
				manifest.byteLength,
				hashBytes,
				encodeGlobals(manifest.globals),
				manifest.state ?? null,
				manifest.identity ? JSON.stringify(manifest.identity) : null
			);
			for (const g of changed)
				run(`DELETE FROM ${groups} WHERE g = ? AND epoch < ?`, g, manifest.epoch);
			run(`DELETE FROM ${manifests} WHERE epoch < ?`, manifest.epoch);
			return {
				storedBytes: changed.length * groupBytes + hashBytes.byteLength,
				rowsWritten: changed.length + 1
			};
		}
	};
}

/**
 * DO SQLite store with one row per group of `groupPages` pages (default 16, 1 MiB). Keep one value
 * of `groupPages` per prefix. Commit must run in one synchronous span. `commit` copies every page
 * out before it returns, so `saveCheckpoint` hands it views of the live memory. `clear()` deletes
 * the store's rows and leaves the tables.
 */
export function sqlCheckpointStore(
	sql: SqlStorage,
	options?: SqlStoreOptions
): CheckpointStore & { clear(): void } {
	return openSqlStore(sql, options);
}

/** Options for `saveCheckpoint`. */
export interface SaveOptions {
	globals?: Record<string, WebAssembly.Global>;
	state?: string;
	stateJson?: unknown;
	/**
	 * Named parts that say what wrote this checkpoint, such as `{ binary, driver }`. Stored in the
	 * manifest; `loadCheckpoint` compares them with its own `identity` option.
	 */
	identity?: Record<string, string>;
	/**
	 * Clock for `phases`, default `performance.now()`. On Workers that clock does not advance inside
	 * a synchronous span, so pass one that does, or read `phases` as zero.
	 */
	now?: () => number;
}

/** What `saveCheckpoint` wrote. */
export interface SaveResult {
	epoch: number;
	pagesWritten: number;
	/** Page bytes that changed, `pagesWritten` times 65,536. */
	bytesWritten: number;
	/** Blob bytes the store bound to its rows, when the store reports it (the SQL stores do). */
	storedBytes?: number;
	/** Rows the store inserted, the manifest row included, when the store reports it. */
	rowsWritten?: number;
	/** Milliseconds spent hashing and collecting pages, and in `store.commit`. */
	phases: { encodeMs: number; commitMs: number };
}

/**
 * Writes the pages that changed since the last manifest, with the globals and host state.
 *
 * Peak memory above the live memory: a store with `copiesPages` set (the SQL stores, and a derived
 * store without a parent cache) receives views of the live memory and copies each page inside
 * `commit`, so the save holds the store's own row buffers and nothing else. Any other store gets a
 * copy of every changed page, which on a first checkpoint is a second copy of the whole memory.
 * It opens no transaction, so a caller that holds one may call it inside.
 */
export function saveCheckpoint(
	store: CheckpointStore,
	memory: WebAssembly.Memory,
	options: SaveOptions = {}
): SaveResult {
	if (options.state !== undefined && options.stateJson !== undefined)
		throw new TypeError('pass state or stateJson, not both');
	const now = options.now ?? (() => performance.now());
	const started = now();
	const hashes = hashPages(memory);
	const previous = store.latest();
	const changed = changedPages(hashes, previous?.hashes);
	const view = new Uint8Array(memory.buffer);
	const pages = new Map<number, Uint8Array>();
	for (const page of changed) {
		const from = page * pageBytes;
		pages.set(
			page,
			store.copiesPages
				? view.subarray(from, from + pageBytes)
				: view.slice(from, from + pageBytes)
		);
	}
	const epoch = (previous?.epoch ?? 0) + 1;
	const globals: Record<string, GlobalValue> = {};
	for (const [name, global] of Object.entries(options.globals ?? {}))
		globals[name] = global.value as GlobalValue;
	const encoded = now();
	const report = store.commit(
		{
			epoch,
			byteLength: memory.buffer.byteLength,
			hashes,
			globals,
			state:
				options.state ??
				(options.stateJson === undefined ? undefined : JSON.stringify(options.stateJson)),
			...(options.identity ? { identity: { ...options.identity } } : {})
		},
		pages
	);
	const committed = now();
	return {
		epoch,
		pagesWritten: changed.length,
		bytesWritten: changed.length * pageBytes,
		...(report ? { storedBytes: report.storedBytes, rowsWritten: report.rowsWritten } : {}),
		phases: { encodeMs: encoded - started, commitMs: committed - encoded }
	};
}

/** What `peekCheckpoint` reads from the newest manifest. */
export interface CheckpointPeek {
	epoch: number;
	/** Size of the saved memory in 64 KiB pages. */
	pages: number;
	state?: string;
	identity?: Record<string, string>;
	json<T>(): T;
}

/**
 * Reads the newest manifest without touching any memory or page, or returns undefined when the store
 * is empty. The page count is what a restore needs to size the memory before `loadCheckpoint`.
 */
export function peekCheckpoint(store: CheckpointStore): CheckpointPeek | undefined {
	const manifest = store.latest();
	if (!manifest) return undefined;
	const { state } = manifest;
	return {
		epoch: manifest.epoch,
		pages: manifest.byteLength / pageBytes,
		state,
		...(manifest.identity ? { identity: manifest.identity } : {}),
		json<T>(): T {
			return (state === undefined ? undefined : JSON.parse(state)) as T;
		}
	};
}

/** Options for `loadCheckpoint`. */
export interface LoadOptions {
	globals?: Record<string, WebAssembly.Global>;
	/**
	 * Reads, verifies and writes this many pages at a time, so a load holds one batch above the
	 * memory and not a second copy of the image. Default: every page is read and verified before any
	 * is written. A hash failure in batch mode leaves the pages before it written: drop the memory and
	 * do not run the guest. The globals are already set by then.
	 */
	batchPages?: number;
	/** Parts that must equal the ones saved with the checkpoint, or the load throws code `identity`. */
	identity?: Record<string, string>;
	/** The epoch the caller expects the newest checkpoint to have, or the load throws code `epoch`. */
	expectEpoch?: number;
}

/**
 * Throws `CheckpointError` with code `epoch` or `identity` when the manifest differs from what the
 * caller expects. Shared by every load; a custom `SliceCheckpoint.load` can call it too.
 */
export function checkManifest(
	manifest: CheckpointManifest,
	expect: Pick<LoadOptions, 'identity' | 'expectEpoch'>
): void {
	if (expect.expectEpoch !== undefined && manifest.epoch !== expect.expectEpoch)
		throw new CheckpointError(
			'epoch',
			`the store holds epoch ${manifest.epoch}, expected ${expect.expectEpoch}`
		);
	const wanted = expect.identity;
	if (!wanted) return;
	const saved = manifest.identity;
	if (!saved) throw new CheckpointError('identity', 'the checkpoint was saved with no identity');
	for (const key of new Set([...Object.keys(wanted), ...Object.keys(saved)])) {
		if (saved[key] !== wanted[key])
			throw new CheckpointError(
				'identity',
				`${key} is ${saved[key] === undefined ? 'absent' : `"${saved[key]}"`} in the checkpoint, ${wanted[key] === undefined ? 'absent' : `"${wanted[key]}"`} here`
			);
	}
}

/**
 * Restores the newest checkpoint into the memory, growing it as needed. By default every page is
 * verified before anything is written; with `batchPages` pages are verified and written a batch at a
 * time, which bounds the peak and leaves the memory partly written when a page fails. Returns
 * undefined when the store is empty. For a runSlice checkpoint, `json()` returns
 * `{budget, measured, steps, host}`.
 */
export function loadCheckpoint(
	store: CheckpointStore,
	memory: WebAssembly.Memory,
	options: LoadOptions = {}
): { epoch: number; state?: string; json<T>(): T } | undefined {
	const batch = options.batchPages;
	if (batch !== undefined && (!Number.isInteger(batch) || batch < 1))
		throw new RangeError('batchPages must be a positive integer');
	const manifest = store.latest();
	if (!manifest) return undefined;
	checkManifest(manifest, options);
	if (manifest.byteLength % pageBytes)
		throw new CheckpointError(
			'manifest',
			`byte length ${manifest.byteLength} is not whole pages`
		);
	const count = manifest.byteLength / pageBytes;
	if (manifest.hashes.length !== count * 2)
		throw new CheckpointError(
			'manifest',
			`${manifest.hashes.length} hash words for ${count} pages`
		);
	if (memory.buffer.byteLength > manifest.byteLength)
		throw new CheckpointError(
			'size',
			`memory holds ${memory.buffer.byteLength} bytes, checkpoint has ${manifest.byteLength}`
		);

	const globals = options.globals ?? {};
	const wanted = Object.keys(globals);
	const recorded = Object.keys(manifest.globals);
	const unmatched = [
		...wanted.filter((n) => !(n in manifest.globals)),
		...recorded.filter((n) => !(n in globals))
	];
	if (unmatched.length)
		throw new CheckpointError('global', `globals differ: ${unmatched.join(', ')}`);

	const missing = (page: number) =>
		new CheckpointError('manifest', `page ${page} has no copy at epoch ${manifest.epoch}`);
	const applyGlobals = () => {
		for (const name of wanted) {
			try {
				globals[name]!.value = manifest.globals[name];
			} catch {
				throw new CheckpointError(
					'global',
					`global ${name} cannot take ${typeof manifest.globals[name]}`
				);
			}
		}
	};
	const grow = () => {
		const have = memory.buffer.byteLength / pageBytes;
		if (have < count) {
			try {
				memory.grow(count - have);
			} catch {
				throw new CheckpointError('size', `memory cannot grow to ${count} pages`);
			}
		}
	};

	if (batch === undefined) {
		const copies = store.pages(
			manifest.epoch,
			Array.from({ length: count }, (_, i) => i)
		);
		const bytes: Uint8Array[] = [];
		const bad: number[] = [];
		for (let page = 0; page < count; page++) {
			const copy = copies.get(page);
			if (!copy || copy.length !== pageBytes) throw missing(page);
			bytes.push(copy);
			const [lo, hi] = hashPages(copy);
			if (lo !== manifest.hashes[page * 2] || hi !== manifest.hashes[page * 2 + 1])
				bad.push(page);
		}
		if (bad.length)
			throw new CheckpointError('hash', `${bad.length} page(s) fail, first ${bad[0]}`);
		applyGlobals();
		grow();
		const view = new Uint8Array(memory.buffer);
		bytes.forEach((page, index) => view.set(page, index * pageBytes));
	} else {
		applyGlobals();
		grow();
		const view = new Uint8Array(memory.buffer);
		for (let from = 0; from < count; from += batch) {
			const to = Math.min(count, from + batch);
			let next = from;
			const take = (index: number, bytes: Uint8Array) => {
				if (index !== next || bytes.length !== pageBytes) throw missing(next);
				const [lo, hi] = hashPages(bytes);
				if (lo !== manifest.hashes[index * 2] || hi !== manifest.hashes[index * 2 + 1])
					throw new CheckpointError(
						'hash',
						`page ${index} fails its hash, the first to fail; ${index} page(s) before it are written, so drop the memory`
					);
				view.set(bytes, index * pageBytes);
				next++;
			};
			const indexes = Array.from({ length: to - from }, (_, i) => from + i);
			if (store.readPages) store.readPages(manifest.epoch, indexes, take);
			else {
				const copies = store.pages(manifest.epoch, indexes);
				for (const index of indexes) {
					const copy = copies.get(index);
					if (!copy) throw missing(index);
					take(index, copy);
				}
			}
			if (next !== to) throw missing(next);
		}
	}

	const { epoch, state } = manifest;
	return {
		epoch,
		state,
		json<T>(): T {
			return (state === undefined ? undefined : JSON.parse(state)) as T;
		}
	};
}

/** Why a slice ended. */
export type StopReason = 'finished' | 'signal' | 'budget';

/**
 * How `runSlice` saves and loads a checkpoint. The default hashes and copies the guest's whole
 * `WebAssembly.Memory`. A guest whose state is larger than its memory, such as a paged guest, passes
 * its own pair (see `pagedCheckpoint`).
 */
export interface SliceCheckpoint {
	/** Commits one checkpoint, all or nothing, and returns its epoch. */
	save(store: CheckpointStore, options: SaveOptions): { epoch: number };
	/** Restores the newest checkpoint, or returns undefined when the store is empty. */
	load(
		store: CheckpointStore,
		options: {
			globals: Record<string, WebAssembly.Global>;
			identity?: Record<string, string>;
			expectEpoch?: number;
		}
	): { epoch: number; state?: string } | undefined;
}

/** Options for `runSlice`. */
export interface SliceOptions {
	/** Replaces the whole-memory checkpoint; default saves and loads `memory`. */
	checkpoint?: SliceCheckpoint;
	storage: DurableObjectStorage;
	memory: WebAssembly.Memory;
	globals?: Record<string, WebAssembly.Global>;
	/** From `cpuSignal()`; cleared at the start of each slice. */
	signal?: CpuSignal;
	/** Runs up to `budgetSteps` guest steps and returns at a quiescent point. */
	run(budgetSteps: number): StopReason | Promise<StopReason>;
	/** The guest's monotonic step counter. */
	steps(): number;
	/** Step budget of the first slice, default 2000. */
	initialBudget?: number;
	/** Host state saved with each checkpoint. */
	state?(): string | undefined;
	/** Called after a restore and before `run`. */
	restore?(state: string | undefined): void;
	/**
	 * Builds the checkpoint store, default `sqlCheckpointStore` over `storage`. `guard` throws when the
	 * platform signal is raised and belongs between the rows of a commit; `sync` flushes the storage.
	 * Pass both through, as in `sqlDerivedCheckpointStore(storage.sql, { guard, sync })`.
	 */
	store?(hooks: { guard?: () => void; sync: () => Promise<void> }): CheckpointStore;
	/**
	 * Runs inside the commit's transaction, after the checkpoint is written. Rows it writes commit
	 * with the checkpoint, or roll back with it when the commit is cut or this throws. Keep it
	 * synchronous and short.
	 */
	within?(): void;
	/**
	 * Saved with every checkpoint, and compared with the newest one when a new isolate restores it:
	 * a difference throws `CheckpointError` with code `identity` before the guest runs. Applies to
	 * the whole-memory and the paged checkpoint; a custom `checkpoint` receives it and decides.
	 */
	identity?: Record<string, string>;
	/**
	 * The epoch a restore must find, from the caller's job record. Checked only when a restore
	 * happens, so a slice that continues in the same isolate does not read it; an empty store is
	 * not a mismatch.
	 */
	expectEpoch?: number;
}

/**
 * The budget `runSlice` retries with after an attempt at `budget` was killed: half of it, never
 * below `floor` (the `initialBudget`). Exported for a host that cuts slices by another means and
 * wants the same policy.
 */
export function halvedBudget(budget: number, floor = 1): number {
	return Math.max(floor, Math.floor(budget / 2));
}

interface Track {
	memory: WebAssembly.Memory;
	budget: number;
	measured: boolean;
	committed: number;
}

interface Envelope {
	budget: number;
	measured: boolean;
	steps: number;
	host?: string;
}

/** A slice whose previous attempt died before it committed. */
export interface SliceLoss {
	/** The event number, which the retry keeps. */
	k: number;
	/** Budget of the attempt that died. */
	from: number;
	/** Budget the retry runs with. */
	to: number;
}

interface Attempt {
	k: number;
	epoch: number;
	budget: number;
	open: boolean;
}

// one row written and flushed before the guest runs; a commit moves the epoch past it
function openAttempts(sql: SqlStorage) {
	const run = (query: string, ...bindings: (string | number | null | ArrayBuffer)[]) =>
		sql.exec(query, ...bindings).toArray();
	run(
		'CREATE TABLE IF NOT EXISTS continuation_attempt (id INTEGER PRIMARY KEY, k INTEGER NOT NULL, epoch INTEGER NOT NULL, budget INTEGER NOT NULL, open INTEGER NOT NULL)'
	);
	return {
		read(): Attempt | undefined {
			const row = run(
				'SELECT k, epoch, budget, open FROM continuation_attempt WHERE id = 1'
			)[0];
			if (!row) return undefined;
			return {
				k: Number(row.k),
				epoch: Number(row.epoch),
				budget: Number(row.budget),
				open: Number(row.open) !== 0
			};
		},
		mark(attempt: Omit<Attempt, 'open'>) {
			run(
				'INSERT OR REPLACE INTO continuation_attempt (id, k, epoch, budget, open) VALUES (1, ?, ?, ?, 1)',
				attempt.k,
				attempt.epoch,
				attempt.budget
			);
		},
		close() {
			run('UPDATE continuation_attempt SET open = 0 WHERE id = 1');
		}
	};
}

// per storage object: a module-scope entry exists only in the isolate that wrote it
const tracks = new WeakMap<DurableObjectStorage, Track>();
const CUT = new Error('signal raised during a commit');

function readEnvelope(state: string | undefined): Envelope {
	let parsed: Partial<Envelope> | null = null;
	try {
		parsed = JSON.parse(state ?? 'null');
	} catch {
		parsed = null;
	}
	if (
		!parsed ||
		typeof parsed.budget !== 'number' ||
		typeof parsed.measured !== 'boolean' ||
		typeof parsed.steps !== 'number'
	)
		throw new CheckpointError('manifest', 'checkpoint state is not a runSlice record');
	return {
		budget: parsed.budget,
		measured: parsed.measured,
		steps: parsed.steps,
		host: parsed.host
	};
}

/**
 * Runs one alarm event of a guest: restores or commits as needed, runs the guest with the event
 * budget, and commits at a budget stop. A signal stop writes nothing before it re-arms.
 * The manifest state holds a runSlice record (budget, step count, host state), so
 * `loadCheckpoint(...).json()` returns that record for checkpoints written here.
 * Before the guest runs, an attempt row with the event number and budget is written and flushed.
 * An event that starts in a new isolate and finds an attempt with no commit after it knows the
 * previous attempt was killed: it halves that budget (never below `initialBudget`), stops doubling
 * and reports the halving in `lost`.
 * Call it from alarm().
 */
export async function runSlice(options: SliceOptions): Promise<{
	finished: boolean;
	restored: boolean;
	stop: StopReason | 'cut';
	epoch: number;
	budget: number;
	lost?: SliceLoss;
}> {
	const { storage, memory, signal, run, steps, initialBudget = 2000 } = options;
	if (!Number.isInteger(initialBudget) || initialBudget < 1)
		throw new RangeError(`initialBudget must be a positive integer, got ${initialBudget}`);
	const globals = options.globals ?? {};
	const guard = signal
		? () => {
				if (signal.raised) throw CUT;
			}
		: undefined;
	const hooks = { sync: () => storage.sync(), ...(guard ? { guard } : {}) };
	const store = options.store?.(hooks) ?? openSqlStore(storage.sql, { sync: hooks.sync }, guard);
	const attempts = openAttempts(storage.sql);
	const save = options.checkpoint?.save ?? ((s, o) => saveCheckpoint(s, memory, o));
	const load = options.checkpoint?.load ?? ((s, o) => loadCheckpoint(s, memory, o));
	const commit = (budget: number, measured: boolean) =>
		storage.transactionSync(() => {
			const saved = save(store, {
				globals,
				...(options.identity ? { identity: options.identity } : {}),
				state: JSON.stringify({
					budget,
					measured,
					steps: steps(),
					host: options.state?.()
				} satisfies Envelope)
			});
			options.within?.();
			return saved;
		});
	let lost: SliceLoss | undefined;
	const outcome = (
		finished: boolean,
		restored: boolean,
		stop: StopReason | 'cut',
		budget: number
	) => ({
		finished,
		restored,
		stop,
		epoch: store.latest()?.epoch ?? 0,
		budget,
		...(lost ? { lost } : {})
	});
	const signalStop = async (
		track: Track,
		ran: number,
		restored: boolean,
		stop: 'signal' | 'cut'
	) => {
		track.budget = Math.max(initialBudget, Math.round(0.7 * ran));
		track.measured = true;
		await storage.setAlarm(Date.now());
		// no commit follows this attempt, so close it after the re-arm
		attempts.close();
		return outcome(false, restored, stop, track.budget);
	};

	signal?.clear();
	let track: Track;
	let restored = false;
	const known = tracks.get(storage);
	const attempt = attempts.read();
	// a live track means the previous call ended in this isolate; only a kill removes the isolate
	const live = known !== undefined && known.memory === memory;
	if (!live && attempt?.open && attempt.epoch === (store.latest()?.epoch ?? 0))
		lost = {
			k: attempt.k,
			from: attempt.budget,
			to: halvedBudget(attempt.budget, initialBudget)
		};
	const k = attempt ? (lost ? attempt.k : attempt.k + 1) : 1;
	if (known && live) {
		track = known;
		if (steps() > track.committed) {
			try {
				commit(track.budget, track.measured);
			} catch (error) {
				if (error !== CUT) throw error;
				return signalStop(track, 0, restored, 'cut');
			}
			track.committed = steps();
			await storage.sync();
		}
	} else {
		let budget = initialBudget;
		let measured = false;
		let committed = 0;
		const latest = store.latest();
		if (latest) {
			const envelope = readEnvelope(latest.state);
			load(store, {
				globals,
				...(options.identity ? { identity: options.identity } : {}),
				...(options.expectEpoch !== undefined ? { expectEpoch: options.expectEpoch } : {})
			});
			options.restore?.(envelope.host);
			restored = true;
			budget = envelope.budget;
			measured = envelope.measured;
			committed = envelope.steps;
		}
		if (lost) {
			budget = lost.to;
			measured = true;
		}
		track = { memory, budget, measured, committed };
		tracks.set(storage, track);
	}

	attempts.mark({ k, epoch: store.latest()?.epoch ?? 0, budget: track.budget });
	await store.flush?.();

	const before = steps();
	const reason = await run(track.budget);
	const ran = steps() - before;
	if (reason === 'signal' || signal?.raised) return signalStop(track, ran, restored, 'signal');

	if (reason === 'finished') {
		try {
			commit(track.budget, track.measured);
		} catch (error) {
			if (error !== CUT) throw error;
			return signalStop(track, ran, restored, 'cut');
		}
		track.committed = steps();
		await storage.sync();
		return outcome(true, restored, 'finished', track.budget);
	}

	const next = track.measured ? Math.round(1.02 * track.budget) : 2 * track.budget;
	try {
		commit(next, track.measured);
	} catch (error) {
		if (error !== CUT) throw error;
		return signalStop(track, ran, restored, 'cut');
	}
	await storage.sync();
	track.budget = next;
	track.committed = steps();
	await storage.setAlarm(Date.now());
	return outcome(false, restored, 'budget', next);
}
