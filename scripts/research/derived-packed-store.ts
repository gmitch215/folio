import { createPageCodec, type PageCodec } from '../../src/derived/codec.ts';
import type { PageStore } from './elastic-pager.ts';

const slabBytes = 1 << 20;
const slabShift = 20;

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
 * 10 bytes a page instead of an object a page. A frame that fits the slot its page already holds is
 * overwritten there; a larger one is appended and the old slot becomes dead space, which a compaction
 * rewrites once the dead bytes outweigh the live ones. A zero page takes no slab bytes.
 */
export class PackedPageStore implements PageStore {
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
