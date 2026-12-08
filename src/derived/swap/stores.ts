import type { ElasticSql } from '../../memory/elastic-sql.ts';
import { createPageCodec, isZeroPage, type PageCodec } from '../codec.ts';
import { derivedHolder, type DerivedHolderOptions } from '../holder.ts';
import { decodeDerived, encodeDerived } from '../image.ts';
import type { PageStore } from './pager.ts';

/** A page store that also says how much of what it holds sits in isolate memory. */
export interface SwapStore extends PageStore {
	/** bytes of the store held in isolate memory, the part the platform meter counts */
	readonly residentBytes: number;
	readonly peakResidentBytes?: number;
}

const slabBytes = 1 << 20;
const slabShift = 20;

/** Raw pages in memory with no codec: a time floor that saves no bytes against the logical heap. */
export class RawPoolStore implements SwapStore {
	storedBytes = 0;
	peakBytes = 0;
	private pool = new Map<number, Uint8Array>();
	get pages() {
		return this.pool.size;
	}
	get residentBytes() {
		return this.storedBytes;
	}
	get peakResidentBytes() {
		return this.peakBytes;
	}
	read(page: number, into: Uint8Array) {
		const raw = this.pool.get(page);
		if (!raw) throw new Error(`folio.pager: no stored page ${page}`);
		into.set(raw);
	}
	write(page: number, bytes: Uint8Array) {
		let raw = this.pool.get(page);
		if (!raw) {
			raw = new Uint8Array(bytes.length);
			this.pool.set(page, raw);
			this.storedBytes += bytes.length;
			this.peakBytes = this.storedBytes;
		}
		raw.set(bytes);
	}
}

/** Evicted pages of a paged module held as derived blocks, one block per 64 KiB page. */
export class DerivedPageStore implements SwapStore {
	peakBytes = 0;
	private holder;
	private version = 0;
	constructor(options: DerivedHolderOptions = {}, codec: PageCodec = createPageCodec()) {
		this.holder = derivedHolder(codec, options);
	}
	get storedBytes() {
		return this.holder.stats().storedBytes;
	}
	get residentBytes() {
		return this.storedBytes;
	}
	get peakResidentBytes() {
		return this.peakBytes;
	}
	get stats() {
		return this.holder.stats();
	}
	read(page: number, into: Uint8Array) {
		if (this.holder.read(page, into) === undefined)
			throw new Error(`folio.pager: no stored page ${page}`);
	}
	write(page: number, bytes: Uint8Array) {
		this.holder.write(page, ++this.version, bytes);
		this.peakBytes = Math.max(this.peakBytes, this.storedBytes);
	}
}

/** Where blocks go when the pool is full; the answer to both calls must be synchronous. */
export interface BlockSpill {
	get(page: number): Uint8Array | undefined;
	put(page: number, block: Uint8Array): void;
}

export interface TieredOptions {
	/** bytes of encoded blocks kept in the isolate before the oldest spill */
	poolBytes: number;
	/** the instantiate image of linear memory, for the module predictor */
	module?: Uint8Array;
	/** zstd level of the block form, default 1 */
	zstdLevel?: number;
	/** try the per-page members and the xor form too, at about ten times the encode cost */
	search?: boolean;
	codec?: PageCodec;
}

interface Held {
	block: Uint8Array;
	dirty: boolean;
}

/**
 * Evicted pages of a paged module in two tiers: derived blocks in memory up to `poolBytes`, then
 * the spill (SQLite rows in a Durable Object). Capacity is the logical heap, the memory used is the
 * pool, and a page costs a spill row only after it ages out of the pool.
 */
export class TieredPageStore implements SwapStore {
	peakBytes = 0;
	spillWrites = 0;
	spillReads = 0;
	poolHits = 0;
	/** bytes of blocks written to the spill, which sit outside the isolate */
	spilledBytes = 0;
	private spilledSizes = new Map<number, number>();
	private pool = new Map<number, Held>();
	private bytes = 0;
	private codec: PageCodec;
	private spill: BlockSpill;
	private options: TieredOptions;
	constructor(spill: BlockSpill, options: TieredOptions) {
		this.spill = spill;
		this.options = options;
		this.codec = options.codec ?? createPageCodec();
	}
	/** bytes held in the isolate; blocks in the spill are not counted */
	get storedBytes() {
		return this.bytes;
	}
	get residentBytes() {
		return this.bytes;
	}
	get peakResidentBytes() {
		return this.peakBytes;
	}
	get pooledPages() {
		return this.pool.size;
	}
	read(page: number, into: Uint8Array) {
		let held = this.pool.get(page);
		if (held) {
			this.poolHits++;
			this.pool.delete(page);
			this.pool.set(page, held);
		} else {
			const block = this.spill.get(page);
			if (!block) throw new Error(`folio.pager: no stored page ${page}`);
			this.spillReads++;
			held = { block, dirty: false };
			this.admit(page, held);
		}
		// a 4 KiB page is one codec frame; a 64 KiB page is a derived block
		if (into.length === 4096) this.codec.decode(held.block, into, { index: page });
		else
			decodeDerived(
				this.codec,
				held.block,
				{ index: page, module: this.options.module },
				into
			);
	}
	write(page: number, bytes: Uint8Array) {
		const block =
			bytes.length === 4096
				? this.codec.encode(bytes, { index: page })
				: this.options.search
					? this.searched(page, bytes)
					: this.fast(bytes);
		const old = this.pool.get(page);
		if (old) {
			this.bytes -= old.block.length;
			this.pool.delete(page);
		}
		this.admit(page, { block, dirty: true });
	}
	private searched(page: number, bytes: Uint8Array) {
		return encodeDerived(this.codec, bytes, {
			index: page,
			module: this.options.module,
			zstdLevel: this.options.zstdLevel ?? 6
		});
	}
	// zero is one byte, otherwise one zstd call; raw when zstd does not shrink the page
	private fast(bytes: Uint8Array) {
		if (isZeroPage(bytes)) return Uint8Array.of(2);
		const z = this.codec.encodeBlock(bytes, this.options.zstdLevel ?? 1);
		if (z.length >= bytes.length) {
			const raw = new Uint8Array(bytes.length + 1);
			raw[0] = 3;
			raw.set(bytes, 1);
			return raw;
		}
		const out = new Uint8Array(z.length + 1);
		out[0] = 4;
		out.set(z, 1);
		return out;
	}
	private admit(page: number, held: Held) {
		this.pool.set(page, held);
		this.bytes += held.block.length;
		this.peakBytes = Math.max(this.peakBytes, this.bytes);
		while (this.bytes > this.options.poolBytes && this.pool.size > 0) {
			const [oldest, entry] = this.pool.entries().next().value!;
			this.pool.delete(oldest);
			this.bytes -= entry.block.length;
			if (entry.dirty) {
				this.spill.put(oldest, entry.block);
				this.spillWrites++;
				this.spilledBytes += entry.block.length - (this.spilledSizes.get(oldest) ?? 0);
				this.spilledSizes.set(oldest, entry.block.length);
			}
		}
	}
}

/** A Durable Object's `ctx.storage.sql`, or `node:sqlite`, as the spill. */
export interface SqlLike {
	exec(query: string, ...bindings: unknown[]): { toArray(): Record<string, unknown>[] };
}

export class SqlBlockSpill implements BlockSpill {
	rows = 0;
	private seen = new Set<number>();
	private sql: SqlLike;
	private table: string;
	constructor(sql: SqlLike, table = 'folio_pager_blocks') {
		this.sql = sql;
		this.table = table;
		sql.exec(
			`CREATE TABLE IF NOT EXISTS ${table} (page INTEGER PRIMARY KEY, value BLOB NOT NULL)`
		);
		sql.exec(`DELETE FROM ${table}`);
	}
	get(page: number) {
		const row = this.sql
			.exec(`SELECT value FROM ${this.table} WHERE page = ?`, page)
			.toArray()[0];
		const value = row?.['value'];
		if (value instanceof ArrayBuffer) return new Uint8Array(value);
		return value instanceof Uint8Array ? value : undefined;
	}
	put(page: number, block: Uint8Array) {
		this.sql.exec(
			`INSERT OR REPLACE INTO ${this.table} (page, value) VALUES (?, ?)`,
			page,
			block.slice().buffer
		);
		if (!this.seen.has(page)) {
			this.seen.add(page);
			this.rows++;
		}
	}
}

export interface PackedOptions {
	/** bytes in a page, 4096 for the page codec */
	pageBytes?: number;
	codec?: PageCodec;
	/** a table of this many pages is allocated up front and grows by doubling */
	pages?: number;
	/** dead bytes below which the slabs are never compacted, default 4 MiB */
	minDead?: number;
	/** dead bytes over live bytes that trigger a compaction, default 1 */
	deadRatio?: number;
}

/**
 * Pages of a paged module held as page codec frames in shared 1 MiB slabs, with an index of
 * 10 bytes a page instead of an object a page. A frame that fits the slot its page already holds
 * is overwritten there; a larger one is appended and the old slot becomes dead space. A compaction
 * rewrites the live frames once the dead bytes outweigh them. A zero page takes no slab bytes.
 */
export class PackedPageStore implements SwapStore {
	peakBytes = 0;
	private codec: PageCodec;
	private size: number;
	private slabs: Uint8Array[] = [];
	private used = 0;
	// slot offset, frame length (0 is a zero page) and slot capacity, by page number
	private at = new Uint32Array(0);
	private len = new Uint16Array(0);
	private cap = new Uint16Array(0);
	private present = new Uint8Array(0);
	private live = 0;
	private dead = 0;
	compactions = 0;
	private minDead: number;
	private deadRatio: number;

	constructor(options: PackedOptions = {}) {
		this.minDead = options.minDead ?? 4 << 20;
		this.deadRatio = options.deadRatio ?? 1;
		this.codec = options.codec ?? createPageCodec();
		this.size = options.pageBytes ?? 4096;
		this.grow(options.pages ?? 1 << 16);
	}

	/** bytes the slabs hold, live and dead, plus the index */
	get storedBytes() {
		return this.slabs.length * slabBytes + this.at.length * 9;
	}

	get residentBytes() {
		return this.storedBytes;
	}

	get peakResidentBytes() {
		return this.peakBytes;
	}

	get liveBytes() {
		return this.live;
	}

	private grow(pages: number) {
		const bigger = <T extends Uint8Array | Uint16Array | Uint32Array>(
			old: T,
			Ctor: new (n: number) => T
		) => {
			const next = new Ctor(pages);
			next.set(old);
			return next;
		};
		this.at = bigger(this.at, Uint32Array);
		this.len = bigger(this.len, Uint16Array);
		this.cap = bigger(this.cap, Uint16Array);
		this.present = bigger(this.present, Uint8Array);
	}

	private place(length: number): number {
		const slab = this.used >>> slabShift;
		const within = this.used & (slabBytes - 1);
		if (within + length > slabBytes) {
			this.used = (slab + 1) << slabShift;
			return this.place(length);
		}
		while (this.slabs.length <= slab) this.slabs.push(new Uint8Array(slabBytes));
		const at = this.used;
		this.used += length;
		return at;
	}

	private frame(at: number, length: number) {
		return this.slabs[at >>> slabShift]!.subarray(
			at & (slabBytes - 1),
			(at & (slabBytes - 1)) + length
		);
	}

	read(page: number, into: Uint8Array) {
		if (page >= this.present.length || !this.present[page])
			throw new Error(`folio.pager: no stored page ${page}`);
		const length = this.len[page]!;
		if (length === 0) into.fill(0);
		else this.codec.decode(this.frame(this.at[page]!, length), into, { index: page });
	}

	write(page: number, bytes: Uint8Array) {
		if (bytes.length !== this.size) throw new RangeError(`pages are ${this.size} bytes`);
		if (page >= this.present.length) {
			let pages = this.present.length;
			while (pages <= page) pages *= 2;
			this.grow(pages);
		}
		let zero = true;
		const words = new Uint32Array(bytes.buffer, bytes.byteOffset, bytes.length >>> 2);
		for (let i = 0; i < words.length; i++)
			if (words[i] !== 0) {
				zero = false;
				break;
			}
		if (this.present[page]) {
			this.live -= this.len[page]!;
		}
		if (zero) {
			// the slot it held is dead space now, and a zero page owns no slot
			if (this.present[page]) this.dead += this.cap[page]!;
			this.len[page] = 0;
			this.cap[page] = 0;
			this.present[page] = 1;
			return;
		}
		const frame = this.codec.encode(bytes, { index: page });
		if (this.present[page] && frame.length <= this.cap[page]!) {
			this.frame(this.at[page]!, frame.length).set(frame);
		} else {
			if (this.present[page]) this.dead += this.cap[page]!;
			this.at[page] = this.place(frame.length);
			this.cap[page] = frame.length;
			this.frame(this.at[page]!, frame.length).set(frame);
		}
		this.len[page] = frame.length;
		this.present[page] = 1;
		this.live += frame.length;
		if (this.dead > Math.max(this.live * this.deadRatio, this.minDead)) this.compact();
		this.peakBytes = Math.max(this.peakBytes, this.storedBytes);
	}

	// rewrites every live frame into fresh slabs
	private compact() {
		const old = this.slabs;
		const oldAt = this.at.slice();
		const oldSlabs = (at: number, length: number) =>
			old[at >>> slabShift]!.subarray(at & (slabBytes - 1), (at & (slabBytes - 1)) + length);
		this.slabs = [];
		this.used = 0;
		this.dead = 0;
		for (let page = 0; page < this.present.length; page++) {
			if (!this.present[page] || this.len[page] === 0) continue;
			const length = this.len[page]!;
			const frame = oldSlabs(oldAt[page]!, length);
			const at = this.place(length);
			this.frame(at, length).set(frame);
			this.at[page] = at;
			this.cap[page] = length;
		}
		this.compactions++;
	}
}

/** Options of `swapPoolStore`. `zstd` and `derived` are holder modes; `raw` keeps pages uncoded. */
export interface SwapPoolOptions {
	mode?: 'raw' | 'zstd' | 'derived';
	codec?: PageCodec;
	zstdLevel?: number;
	module?: Uint8Array;
}

/** Evicted pages held in isolate memory, in the form `mode` picks. The default is `zstd`. */
export function swapPoolStore(options: SwapPoolOptions = {}): SwapStore {
	const mode = options.mode ?? 'zstd';
	if (mode === 'raw') return new RawPoolStore();
	return new DerivedPageStore(
		{ mode, zstdLevel: options.zstdLevel, module: options.module },
		options.codec
	);
}

/** Evicted pages in two tiers, the pool in isolate memory and the rest in `spill`. */
export function swapTieredStore(options: TieredOptions & { spill: BlockSpill }): SwapStore {
	return new TieredPageStore(options.spill, options);
}

/** Pages packed into shared slabs, several to a slab. */
export function swapPackedStore(options: PackedOptions = {}): SwapStore {
	return new PackedPageStore(options);
}

/** SQLite rows as the spill of a tiered store, one row per page. */
export function sqlSpill(sql: ElasticSql, options: { table?: string } = {}): BlockSpill {
	return new SqlBlockSpill(sql, options.table);
}
