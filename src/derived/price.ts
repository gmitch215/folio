import {
	codecPageBytes,
	createPageCodec,
	frameMember,
	isZeroPage,
	type PageCodec,
	type PageMember
} from './codec.ts';
import { modulePageAt } from './module-image.ts';

/** Options for pricing a chain of memory images. */
export interface PriceOptions {
	/** The instantiate image of linear memory, the predictor for pages a program has not written. */
	module?: Uint8Array;
	/** Codec to use, default `createPageCodec()`. */
	codec?: PageCodec;
}

/** What one image costs under the codec, in bytes. Each coded page costs its frame plus a 2-byte length. */
export interface ImagePrice {
	/** Bytes of the whole codec pages in the image. */
	rawBytes: number;
	/** Codec pages priced. */
	pages: number;
	/** Pages that are all zero. */
	zeroPages: number;
	/** Pages equal to the same page of the previous image; 0 for the first image. */
	unchangedPages: number;
	/** Every page coded alone (against the module image when given). */
	standaloneBytes: number;
	/** Every page coded against the previous image, unchanged pages at 2 bytes. Equals standalone for the first image. */
	incrementalBytes: number;
	/** Pages by the member the standalone coding chose. */
	standaloneMembers: Partial<Record<PageMember, number>>;
	/** Pages by the member the incremental coding chose; `same` counts unchanged pages. */
	incrementalMembers: Partial<Record<PageMember | 'same', number>>;
}

/** Totals over a chain, with the expansion ratios (raw bytes over coded bytes). */
export interface ChainPrice {
	/** One price per image, in order. */
	images: ImagePrice[];
	/** Raw bytes of every image. */
	rawBytes: number;
	/** Bytes with every page coded alone. */
	standaloneBytes: number;
	/** Bytes with each page coded against the previous image. */
	incrementalBytes: number;
	/** Raw bytes over standalone bytes. */
	standaloneExpansion: number;
	/** Raw bytes over incremental bytes. */
	incrementalExpansion: number;
}

function same(a: Uint8Array, b: Uint8Array): boolean {
	for (let i = 0; i < a.length; i++) if (a[i] !== b[i]) return false;
	return true;
}

function bump<K extends string>(counts: Partial<Record<K, number>>, key: K): void {
	counts[key] = (counts[key] ?? 0) + 1;
}

/**
 * Prices one image: coded alone, and coded against `parent` when there is one. Page `i` of `parent`
 * is the parent of page `i`; an image longer than its parent has no parent for the pages past it.
 * Images need not be whole Wasm pages; a trailing partial codec page is ignored.
 */
export function priceImage(
	image: Uint8Array,
	parent: Uint8Array | undefined,
	options: PriceOptions = {}
): ImagePrice {
	const codec = options.codec ?? createPageCodec();
	const pages = Math.floor(image.length / codecPageBytes);
	const out: ImagePrice = {
		rawBytes: pages * codecPageBytes,
		pages,
		zeroPages: 0,
		unchangedPages: 0,
		standaloneBytes: 0,
		incrementalBytes: 0,
		standaloneMembers: {},
		incrementalMembers: {}
	};
	for (let i = 0; i < pages; i++) {
		const page = image.subarray(i * codecPageBytes, (i + 1) * codecPageBytes);
		const module = modulePageAt(options.module, i);
		const par =
			parent && (i + 1) * codecPageBytes <= parent.length
				? parent.subarray(i * codecPageBytes, (i + 1) * codecPageBytes)
				: undefined;
		const zero = isZeroPage(page);
		if (zero) out.zeroPages++;
		let alone = 2;
		let aloneMember: PageMember = 'zero';
		if (!zero) {
			const frame = codec.encode(page, { index: i, module });
			alone += frame.length;
			aloneMember = frameMember(frame) ?? 'raw';
		}
		bump(out.standaloneMembers, aloneMember);
		out.standaloneBytes += alone;
		if (!par) {
			out.incrementalBytes += alone;
			bump(out.incrementalMembers, aloneMember);
			continue;
		}
		if (same(page, par)) {
			out.unchangedPages++;
			out.incrementalBytes += 2;
			bump(out.incrementalMembers, 'same');
			continue;
		}
		const frame = codec.encode(page, { index: i, parent: par, module });
		out.incrementalBytes += 2 + frame.length;
		bump(out.incrementalMembers, frameMember(frame) ?? 'raw');
	}
	return out;
}

/**
 * Prices a chain of images in order, each against the one before it, and returns the totals and
 * the expansion ratios. This is the same ladder the engine's report prints (zero, module image,
 * parent page, word deltas, zstd) at the library's catalog, without the oracle: the codec picks the
 * smallest member among the catalog's, which is what a store would store.
 */
export function priceChain(images: Iterable<Uint8Array>, options: PriceOptions = {}): ChainPrice {
	const codec = options.codec ?? createPageCodec();
	const list: ImagePrice[] = [];
	let previous: Uint8Array | undefined;
	for (const image of images) {
		list.push(priceImage(image, previous, { ...options, codec }));
		previous = image;
	}
	const rawBytes = list.reduce((n, p) => n + p.rawBytes, 0);
	const standaloneBytes = list.reduce((n, p) => n + p.standaloneBytes, 0);
	const incrementalBytes = list.reduce((n, p) => n + p.incrementalBytes, 0);
	return {
		images: list,
		rawBytes,
		standaloneBytes,
		incrementalBytes,
		standaloneExpansion: standaloneBytes ? rawBytes / standaloneBytes : 0,
		incrementalExpansion: incrementalBytes ? rawBytes / incrementalBytes : 0
	};
}
