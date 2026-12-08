import {
	CheckpointError,
	hashPages,
	type CheckpointManifest,
	type CheckpointStore,
	type CommitReport,
	type SqlStorage
} from '../memory/continuation.ts';
import { pageBytes } from '../memory/pages.ts';
import {
	compileCodec,
	createPageCodec,
	createPageDecoder,
	type EncodeObjective,
	type PageCodec,
	type PageDecoder
} from './codec.ts';
import { blockKind, decodeDerived, encodeDerived } from './image.ts';

/** Counters a derived checkpoint store keeps since it was opened. */
export interface DerivedStoreStats {
	/** Commits since the store was opened. */
	commits: number;
	/** Group rows written, keyframe rows included. */
	rowsWritten: number;
	/** Group rows deleted by pruning and compaction. */
	rowsDeleted: number;
	/** Groups rewritten as a keyframe row because the chain reached `maxChain`. */
	compactions: number;
	/** Bytes of block data written, before the row's own overhead. */
	bytesWritten: number;
	/** Wasm pages the commits received. */
	pagesReceived: number;
	/** Wasm pages whose parent was served from the in-memory cache. */
	cacheHits: number;
}

/** Options of the derived checkpoint stores. */
export interface DerivedStoreOptions {
	/**
	 * Delta bytes a group may hold, as a multiple of its keyframe row's bytes, before the next commit
	 * rewrites it as a keyframe row. Default 0.25, so a group stores at most about one and a quarter times its keyframe.
	 * `Infinity` leaves compaction to `maxChain`.
	 */
	maxBloat?: number;
	/** Wasm pages per stored row, default 16. Keep one value per prefix. */
	groupPages?: number;
	/** Most delta rows a group keeps before the next commit rewrites it as a keyframe, default 8. */
	maxChain?: number;
	/** The instantiate image of linear memory, the predictor for pages a program has not written. */
	module?: Uint8Array;
	/** Encoder, default `createPageCodec()` made on the first commit. */
	codec?: PageCodec;
	/** Decoder for reads, default the codec when there is one, else `createPageDecoder()`. */
	decoder?: PageDecoder;
	/** Bytes of recently committed pages kept as parents, default 0. */
	cacheBytes?: number;
	/** zstd level for the whole-block candidate of each page, 1 to 12, default 6; 0 turns it off. */
	zstdLevel?: number;
	/** Which members the page frames may use, default `fast`; `bytes` codes the smallest frame. */
	objective?: EncodeObjective;
	/** SQL stores only: becomes the store's `flush`; pass `() => storage.sync()` in a Durable Object. */
	sync?: () => Promise<void>;
	/** SQL stores only: table name prefix, default `derived_`. */
	prefix?: string;
	/** Called after each group row is written; throw to abandon the commit with the previous checkpoint whole. */
	guard?: () => void;
	/**
	 * Most bytes one commit may store, the manifest's hashes included. A commit over it throws
	 * `CheckpointError('budget')` before it writes a row, so the previous checkpoint stays whole.
	 */
	maxStoredBytes?: number;
}

/**
 * A `CheckpointStore` that keeps pages as derived blocks and reports what it wrote. `copiesPages` is
 * true unless `cacheBytes` is set, because the parent cache keeps the pages it is given.
 */
export interface DerivedCheckpointStore extends CheckpointStore {
	/** The counters since the store was opened. */
	stats(): DerivedStoreStats;
	/** Deletes every row and manifest the store wrote, empties the parent cache and resets `latest()`. */
	clear(): void;
}

interface Row {
	epoch: number;
	key: boolean;
	bytes: Uint8Array;
}

interface RowStore {
	latest(): CheckpointManifest | undefined;
	/** Rows of a group at or below `epoch`, newest first. */
	rows(group: number, epoch: number): Row[];
	put(group: number, row: Row): void;
	/** Deletes rows of a group older than `epoch`; returns how many. */
	prune(group: number, epoch: number): number;
	dropAfter(epoch: number): void;
	putManifest(manifest: CheckpointManifest): void;
	dropManifestsBefore(epoch: number): void;
	clear(): void;
}

type Parsed = Map<number, Uint8Array>;

const zeroHash = hashPages(new Uint8Array(pageBytes));
const zeroPage = new Uint8Array(pageBytes);

const hashIsZero = (hashes: Uint32Array, page: number) =>
	hashes[page * 2] === zeroHash[0] && hashes[page * 2 + 1] === zeroHash[1];

function packRow(blocks: Map<number, Uint8Array>): Uint8Array {
	let total = 2;
	for (const b of blocks.values()) total += 5 + b.length;
	const out = new Uint8Array(total);
	const view = new DataView(out.buffer);
	view.setUint16(0, blocks.size, true);
	let at = 2;
	for (const [slot, b] of [...blocks].sort((x, y) => x[0] - y[0])) {
		out[at] = slot;
		view.setUint32(at + 1, b.length, true);
		out.set(b, at + 5);
		at += 5 + b.length;
	}
	return out;
}

function parseRow(bytes: Uint8Array): Parsed {
	const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
	const count = view.getUint16(0, true);
	const out: Parsed = new Map();
	let at = 2;
	for (let i = 0; i < count; i++) {
		const slot = bytes[at]!;
		const length = view.getUint32(at + 1, true);
		if (at + 5 + length > bytes.length)
			throw new CheckpointError('manifest', 'a stored row ends inside a block');
		out.set(slot, bytes.subarray(at + 5, at + 5 + length));
		at += 5 + length;
	}
	return out;
}

function memoryRows(): RowStore {
	let latest: CheckpointManifest | undefined;
	const rows = new Map<number, Row[]>();
	return {
		latest: () => latest,
		rows: (group, epoch) => (rows.get(group) ?? []).filter((r) => r.epoch <= epoch),
		put(group, row) {
			const list = rows.get(group) ?? [];
			list.unshift(row);
			rows.set(group, list);
		},
		prune(group, epoch) {
			const list = rows.get(group) ?? [];
			const kept = list.filter((r) => r.epoch >= epoch);
			rows.set(group, kept);
			return list.length - kept.length;
		},
		dropAfter(epoch) {
			for (const [g, list] of rows)
				rows.set(
					g,
					list.filter((r) => r.epoch <= epoch)
				);
		},
		putManifest(manifest) {
			latest = manifest;
		},
		dropManifestsBefore() {},
		clear() {
			latest = undefined;
			rows.clear();
		}
	};
}

const blob = (value: unknown) =>
	value instanceof Uint8Array ? value : new Uint8Array(value as ArrayBuffer);

const exact = (bytes: Uint8Array): ArrayBuffer =>
	bytes.byteOffset === 0 && bytes.byteLength === bytes.buffer.byteLength
		? (bytes.buffer as ArrayBuffer)
		: (bytes.slice().buffer as ArrayBuffer);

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

function sqlRows(sql: SqlStorage, prefix: string): RowStore {
	if (!/^[A-Za-z_][A-Za-z0-9_]*$/.test(prefix))
		throw new TypeError('prefix must be a SQL identifier');
	const rowsTable = `${prefix}rows`;
	const manifests = `${prefix}manifest`;
	const run = (query: string, ...bindings: (string | number | null | ArrayBuffer)[]) =>
		sql.exec(query, ...bindings).toArray() as Record<string, unknown>[];
	run(
		`CREATE TABLE IF NOT EXISTS ${rowsTable} (g INTEGER NOT NULL, epoch INTEGER NOT NULL, key INTEGER NOT NULL, bytes BLOB NOT NULL, PRIMARY KEY (g, epoch))`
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
	return {
		latest() {
			const row = run(`SELECT * FROM ${manifests} ORDER BY epoch DESC LIMIT 1`)[0];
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
		clear() {
			run(`DELETE FROM ${rowsTable}`);
			run(`DELETE FROM ${manifests}`);
		},
		rows: (group, epoch) =>
			run(
				`SELECT epoch, key, bytes FROM ${rowsTable} WHERE g = ? AND epoch <= ? ORDER BY epoch DESC`,
				group,
				epoch
			).map((r) => ({
				epoch: Number(r.epoch),
				key: Number(r.key) === 1,
				bytes: blob(r.bytes)
			})),
		put(group, row) {
			run(
				`INSERT INTO ${rowsTable} (g, epoch, key, bytes) VALUES (?, ?, ?, ?)`,
				group,
				row.epoch,
				row.key ? 1 : 0,
				exact(row.bytes)
			);
		},
		prune(group, epoch) {
			const before = Number(
				run(
					`SELECT COUNT(*) AS n FROM ${rowsTable} WHERE g = ? AND epoch < ?`,
					group,
					epoch
				)[0]!.n
			);
			if (before) run(`DELETE FROM ${rowsTable} WHERE g = ? AND epoch < ?`, group, epoch);
			return before;
		},
		dropAfter(epoch) {
			run(`DELETE FROM ${rowsTable} WHERE epoch > ?`, epoch);
		},
		putManifest(m) {
			run(
				`INSERT INTO ${manifests} (epoch, byte_length, hashes, globals, state, identity) VALUES (?, ?, ?, ?, ?, ?)`,
				m.epoch,
				m.byteLength,
				exact(new Uint8Array(m.hashes.slice().buffer)),
				encodeGlobals(m.globals),
				m.state ?? null,
				m.identity ? JSON.stringify(m.identity) : null
			);
		},
		dropManifestsBefore(epoch) {
			run(`DELETE FROM ${manifests} WHERE epoch < ?`, epoch);
		}
	};
}

function open(rows: RowStore, options: DerivedStoreOptions, flush?: () => Promise<void>) {
	const groupPages = options.groupPages ?? 16;
	const maxChain = options.maxChain ?? 8;
	if (!Number.isInteger(groupPages) || groupPages < 1 || groupPages > 255)
		throw new RangeError('groupPages must be an integer from 1 to 255');
	if (!Number.isInteger(maxChain) || maxChain < 1)
		throw new RangeError('maxChain must be a positive integer');
	const maxBloat = options.maxBloat ?? 0.25;
	if (!(maxBloat > 0)) throw new RangeError('maxBloat must be positive');
	const module = options.module;
	let encoder = options.codec;
	let decoder: PageDecoder | undefined = options.decoder ?? options.codec;
	const stats: DerivedStoreStats = {
		commits: 0,
		rowsWritten: 0,
		rowsDeleted: 0,
		compactions: 0,
		bytesWritten: 0,
		pagesReceived: 0,
		cacheHits: 0
	};
	const cacheLimit = options.cacheBytes ?? 0;
	const cache = new Map<number, Uint8Array>();
	let cacheBytes = 0;
	const remember = (page: number, bytes: Uint8Array) => {
		if (cacheLimit < pageBytes) return;
		const old = cache.get(page);
		if (old) cacheBytes -= old.length;
		cache.delete(page);
		cache.set(page, bytes);
		cacheBytes += bytes.length;
		for (const key of cache.keys()) {
			if (cacheBytes <= cacheLimit) break;
			cacheBytes -= cache.get(key)!.length;
			cache.delete(key);
		}
	};

	const parsedOf = new WeakMap<Row, Parsed>();
	const parsed = (row: Row): Parsed => {
		let p = parsedOf.get(row);
		if (!p) parsedOf.set(row, (p = parseRow(row.bytes)));
		return p;
	};

	// the content of one Wasm page: its newest block, applied over its older blocks while it is a delta
	const content = (page: number, list: Row[], from: number, into?: Uint8Array): Uint8Array => {
		const slot = page % groupPages;
		for (let i = from; i < list.length; i++) {
			const block = parsed(list[i]!).get(slot);
			if (!block) continue;
			decoder ??= createPageDecoder();
			const kind = blockKind(block);
			const parent =
				kind === 'delta' || kind === 'xor' ? content(page, list, i + 1) : undefined;
			try {
				return decodeDerived(decoder, block, { index: page, parent, module }, into);
			} catch (error) {
				throw new CheckpointError('manifest', `page ${page}: ${(error as Error).message}`);
			}
		}
		throw new CheckpointError('manifest', `page ${page} has no block in its group`);
	};

	// a page that no row holds yet is new memory, which has no parent, or a page the writer omitted
	// because its manifest hash is the zero hash; reads return no copy and the loader decides
	const holds = (page: number, list: Row[]): boolean =>
		list.some((r) => parsed(r).has(page % groupPages));
	const known = (page: number, list: Row[]): Uint8Array | undefined =>
		holds(page, list) ? content(page, list, 0) : undefined;

	const readBuffer = new Uint8Array(pageBytes);
	return {
		...(flush ? { flush } : {}),
		copiesPages: cacheLimit < pageBytes,
		stats: (): DerivedStoreStats => ({ ...stats }),
		latest: () => rows.latest(),
		clear() {
			rows.clear();
			cache.clear();
			cacheBytes = 0;
		},
		readPages(
			epoch: number,
			indexes: number[],
			visit: (index: number, bytes: Uint8Array) => void
		): void {
			let g = -1;
			let list: Row[] = [];
			for (const index of indexes) {
				const at = Math.floor(index / groupPages);
				if (at !== g) {
					g = at;
					list = rows.rows(g, epoch);
				}
				if (!holds(index, list)) continue;
				visit(index, content(index, list, 0, readBuffer));
			}
		},
		pages(epoch: number, indexes: number[]): Map<number, Uint8Array> {
			const found = new Map<number, Uint8Array>();
			const lists = new Map<number, Row[]>();
			for (const index of indexes) {
				const g = Math.floor(index / groupPages);
				let list = lists.get(g);
				if (!list) lists.set(g, (list = rows.rows(g, epoch)));
				if (!holds(index, list)) continue;
				found.set(index, content(index, list, 0));
			}
			return found;
		},
		commit(manifest: CheckpointManifest, pages: Map<number, Uint8Array>): CommitReport {
			const head = rows.latest();
			const last = head ? head.epoch : 0;
			if (manifest.epoch <= last)
				throw new RangeError(`checkpoint epoch ${manifest.epoch} does not follow ${last}`);
			for (const bytes of pages.values())
				if (bytes.length !== pageBytes)
					throw new RangeError('page bytes must be 65,536 long');
			encoder ??= createPageCodec();
			decoder ??= encoder;
			const byGroup = new Map<number, Map<number, Uint8Array>>();
			for (const [index, bytes] of pages) {
				const g = Math.floor(index / groupPages);
				const group = byGroup.get(g) ?? new Map<number, Uint8Array>();
				group.set(index, bytes);
				byGroup.set(g, group);
			}
			const totalPages = manifest.byteLength / pageBytes;
			const compacted: number[] = [];
			const writes: { g: number; row: Row; blocks: Map<number, Uint8Array> }[] = [];
			let storedBytes = manifest.hashes.byteLength;
			for (const g of [...byGroup.keys()].sort((a, b) => a - b)) {
				const changed = byGroup.get(g)!;
				const list = rows.rows(g, last);
				const sinceKey = list.findIndex((r) => r.key);
				const depth = sinceKey < 0 ? list.length : sinceKey;
				const keyRow = sinceKey < 0 ? undefined : list[sinceKey];
				let deltaBytes = 0;
				for (let i = 0; i < depth; i++) deltaBytes += list[i]!.bytes.length;
				const bloated = keyRow !== undefined && deltaBytes > maxBloat * keyRow.bytes.length;
				const rewrite = list.length === 0 || depth + 1 > maxChain || bloated;
				const blocks = new Map<number, Uint8Array>();
				if (rewrite) {
					const first = g * groupPages;
					for (let p = first; p < Math.min(first + groupPages, totalPages); p++) {
						// a page the caller left out has no block; it is zero when the manifest says so
						const bytes =
							changed.get(p) ??
							(hashIsZero(manifest.hashes, p) ? zeroPage : content(p, list, 0));
						blocks.set(
							p % groupPages,
							encodeDerived(encoder, bytes, {
								index: p,
								module,
								zstdLevel: options.zstdLevel,
								objective: options.objective
							})
						);
					}
					if (list.length > 0) compacted.push(g);
				} else {
					for (const [p, bytes] of changed) {
						let parent = cache.get(p);
						if (parent) stats.cacheHits++;
						else parent = known(p, list);
						blocks.set(
							p % groupPages,
							encodeDerived(encoder, bytes, {
								index: p,
								parent,
								module,
								zstdLevel: options.zstdLevel,
								objective: options.objective
							})
						);
					}
				}
				const packed = packRow(blocks);
				storedBytes += packed.length;
				writes.push({
					g,
					row: { epoch: manifest.epoch, key: rewrite, bytes: packed },
					blocks
				});
			}
			if (options.maxStoredBytes !== undefined && storedBytes > options.maxStoredBytes)
				throw new CheckpointError(
					'budget',
					`the save stores ${storedBytes} bytes, over the ${options.maxStoredBytes} byte limit`
				);
			rows.dropAfter(last);
			for (const { g, row, blocks } of writes) {
				for (const b of blocks.values()) stats.bytesWritten += b.length;
				rows.put(g, row);
				stats.rowsWritten++;
				options.guard?.();
			}
			rows.putManifest(manifest);
			for (const g of compacted) {
				stats.rowsDeleted += rows.prune(g, manifest.epoch);
				stats.compactions++;
			}
			rows.dropManifestsBefore(manifest.epoch);
			for (const [p, bytes] of pages) remember(p, bytes);
			stats.commits++;
			stats.pagesReceived += pages.size;
			return { storedBytes, rowsWritten: byGroup.size + 1 };
		}
	};
}

/**
 * An in-process derived checkpoint store for tests and Node. Behaves as `sqlDerivedCheckpointStore`
 * does, without SQL.
 */
export function memoryDerivedCheckpointStore(
	options: DerivedStoreOptions = {}
): DerivedCheckpointStore {
	return open(memoryRows(), options);
}

/**
 * A Durable Object SQLite store that keeps one row per group of `groupPages` Wasm pages. A commit
 * writes a delta row for each group that changed, holding only the changed pages as blocks against
 * their previous version. After `maxChain` deltas the next commit rewrites the group as a keyframe
 * row and deletes the older rows, which bounds the rows a restore reads. Keep one `groupPages` per
 * prefix. Commit must run in one synchronous span.
 */
export function sqlDerivedCheckpointStore(
	sql: SqlStorage,
	options: DerivedStoreOptions = {}
): DerivedCheckpointStore {
	return open(sqlRows(sql, options.prefix ?? 'derived_'), options, options.sync);
}

const codecs = new WeakMap<WebAssembly.Module, PageCodec>();

/**
 * The codec for a compiled module, made once per module and shared by every caller in the isolate.
 * Without `module` it uses the embedded codec, which compiles on first use. A codec is one Wasm
 * instance with its own memory, so one per isolate is the cost to aim for.
 */
export function derivedCodec(module?: WebAssembly.Module): PageCodec {
	const key = module ?? compileCodec();
	let codec = codecs.get(key);
	if (!codec) codecs.set(key, (codec = createPageCodec(key)));
	return codec;
}

/** Options of `derivedStore`: the store options plus the codec's compiled module. */
export interface DerivedOpenOptions extends DerivedStoreOptions {
	/**
	 * The compiled codec module, such as the `@gmitch215/folio/derived/codec.wasm` import on Workers.
	 * Its codec is made once per module. Ignored when `codec` is given. Not the same as `module`,
	 * which is the guest's instantiate image.
	 */
	codecModule?: WebAssembly.Module;
}

/**
 * Opens `sqlDerivedCheckpointStore` over `sql` with the shared codec of `codecModule`, so opening a
 * store on every request makes no second codec. An explicit `codec` wins.
 */
export function derivedStore(
	sql: SqlStorage,
	options: DerivedOpenOptions = {}
): DerivedCheckpointStore {
	const { codecModule, ...rest } = options;
	return sqlDerivedCheckpointStore(sql, {
		...rest,
		codec: rest.codec ?? derivedCodec(codecModule)
	});
}
