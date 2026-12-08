import type { Pager } from './pager.ts';
import type { SwapStore } from './stores.ts';

/** Parts whose bytes `swapResidency` counts. Every part is optional; a missing one counts as zero. */
export interface ResidencyParts {
	/** The guest memory; its size is reported as `linearMemoryBytes` and is not part of `total`. */
	memory?: WebAssembly.Memory;
	/** A pager whose frames and tables are guest memory. */
	pager?: Pager;
	/** Stores whose `residentBytes` are isolate memory. */
	stores?: ReadonlyArray<Pick<SwapStore, 'residentBytes'>>;
	/** Frame bytes the caller holds outside a pager, such as the chunk frames of a region. */
	frameBytes?: number;
	/** Named byte counts the caller adds, each listed on its own. */
	extras?: Record<string, number>;
}

/** Bytes the library can count, by term. `total` is their sum and is the library's count, not the platform meter. */
export interface SwapResidency {
	/** Frame bytes allocated for the pager's frames (or `frameBytes`). Reserved frames count whether or not they hold a page. */
	frames: number;
	/** The pager's translation table, one entry per page of the 32-bit address space. */
	translationTable: number;
	/** The pager's write table; zero when the layout has none. */
	writeTable: number;
	/** Logical pages that are their own frames and never move. */
	identityPages: number;
	/** Sum of the stores' `residentBytes`. */
	stores: number;
	/** Each extra the caller named. */
	extras: Record<string, number>;
	/** Sum of the terms above. */
	total: number;
	/** The guest memory's size, which the platform counts; zero when no memory was given. Not in `total`. */
	linearMemoryBytes: number;
	/** What `total` leaves out. Always present and never empty. */
	notCounted: string[];
}

const notCounted = [
	'compiled module code',
	'glue functions and their JS source',
	'JS heap of the host',
	'the pager CRC and frame maps',
	'the platform accounting of isolate memory'
];

/**
 * Bytes the swap holds, by term. The total is the library's count and is not the platform meter;
 * `notCounted` lists what it leaves out.
 */
export function swapResidency(parts: ResidencyParts): SwapResidency {
	const pager = parts.pager;
	const residency = pager?.residency();
	const writes = pager?.layout.writeTableBase !== undefined;
	const tableBytes = residency?.tableBytes ?? 0;
	const frames = residency ? residency.frameBytes : (parts.frameBytes ?? 0);
	const translationTable = writes ? tableBytes / 2 : tableBytes;
	const writeTable = writes ? tableBytes / 2 : 0;
	const identityPages = residency?.identityBytes ?? 0;
	const stores = (parts.stores ?? []).reduce((sum, s) => sum + s.residentBytes, 0);
	const extras = { ...(parts.extras ?? {}) };
	const extraSum = Object.values(extras).reduce((sum, n) => sum + n, 0);
	return {
		frames,
		translationTable,
		writeTable,
		identityPages,
		stores,
		extras,
		total: frames + translationTable + writeTable + identityPages + stores + extraSum,
		linearMemoryBytes: parts.memory?.buffer.byteLength ?? 0,
		notCounted: [...notCounted]
	};
}
