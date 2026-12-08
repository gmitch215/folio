import type { Codec } from '../../experiments/elastic-ladder/lz4.ts';
import type { Backend } from '../../experiments/elastic-ladder/store.ts';
import type { PageStore } from '../../src/derived/swap/pager.ts';

export * from '../../src/derived/swap/pager.ts';
export { RawPoolStore } from '../../src/derived/swap/stores.ts';

// the two stores below import experiments/ types, so they stay in research

/** compressed blocks in memory, the repo's V6 tier without the cold-pool cap */
export class Lz4PoolStore implements PageStore {
	storedBytes = 0;
	peakBytes = 0;
	/** writes by packed size in tenths of a page, the last bin holds pages kept raw */
	ratioBins = new Array<number>(11).fill(0);
	private pool = new Map<number, Uint8Array>();
	private codec: Codec;
	constructor(codec: Codec) {
		this.codec = codec;
	}
	get pages() {
		return this.pool.size;
	}
	read(page: number, into: Uint8Array) {
		const packed = this.pool.get(page);
		if (!packed) throw new Error(`folio.pager: no stored page ${page}`);
		this.codec.decompress(packed, into);
	}
	write(page: number, bytes: Uint8Array) {
		const packed = this.codec.compress(bytes);
		this.ratioBins[
			packed.length >= bytes.length ? 10 : Math.floor((10 * packed.length) / bytes.length)
		]!++;
		this.storedBytes += packed.length - (this.pool.get(page)?.length ?? 0);
		this.peakBytes = Math.max(this.peakBytes, this.storedBytes);
		this.pool.set(page, packed);
	}
}

/** raw pages in a repo backend, the V4 tier; the backend must answer synchronously */
export class BackendStore implements PageStore {
	storedBytes = 0;
	private seen = new Set<number>();
	private backend: Backend;
	constructor(backend: Backend) {
		this.backend = backend;
	}
	read(page: number, into: Uint8Array) {
		const bytes = this.backend.read(page);
		if (!bytes || bytes instanceof Promise)
			throw new Error(`folio.pager: no stored page ${page}`);
		into.set(bytes);
	}
	write(page: number, bytes: Uint8Array) {
		const result = this.backend.write(page, bytes);
		if (result instanceof Promise)
			throw new Error('folio.pager: the backend must be synchronous');
		if (!this.seen.has(page)) {
			this.seen.add(page);
			this.storedBytes += bytes.length;
		}
	}
}
