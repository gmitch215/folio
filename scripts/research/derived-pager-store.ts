import { createPageCodec } from '../../src/derived/codec.ts';
import { derivedHolder, type DerivedHolderOptions } from '../../src/derived/holder.ts';
import type { PageStore } from './elastic-pager.ts';

/** evicted pages of a paged module held as derived blocks, one block per 64 KiB page */
export class DerivedPageStore implements PageStore {
	peakBytes = 0;
	private holder;
	private version = 0;
	constructor(options: DerivedHolderOptions = {}) {
		this.holder = derivedHolder(createPageCodec(), options);
	}
	get storedBytes() {
		return this.holder.stats().storedBytes;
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
