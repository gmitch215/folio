import { DerivedError } from './codec.ts';

const wasmPage = 65536;
const fence = 40;
const minChunk = 16;
const fenceHeadOffset = 36;

/**
 * Where a dlmalloc 2.8 heap keeps its state in linear memory, as the module reports it. These are
 * facts of the build, not constants: read them from the layout export of an Emscripten build (an
 * instrumented build such as Drupflare's ledger build exports them; a stock build may not).
 */
export interface DlmallocFacts {
	/** Address of the `malloc_state` struct. */
	mstate: number;
	/** Offsets inside it. */
	offTop: number;
	/** Offset of the top chunk's size in `malloc_state`. */
	offTopsize: number;
	/** Offset of the first segment record in `malloc_state`. */
	offSeg: number;
	/** Offset of `footprint`, default 432 (the Emscripten build the extent study used). */
	offFootprint?: number;
	/** Size of `malloc_state`. */
	sizeofMstate: number;
	/** Start of the heap segment, and where `sbrk` last left the break. */
	heapBase: number;
	/** Where `sbrk` last left the break. */
	brk: number;
	/** End of static data and the high end of the stack. */
	dataEnd: number;
	/** The high end of the stack. */
	stackHigh: number;
	/** Address of the word `sbrk` keeps, when it lives in linear memory. */
	sbrkAddress?: number;
}

/** One word the restore rewrites. */
export interface ExtentPatch {
	/** The word the restore rewrites. */
	field: 'topsize' | 'footprint' | 'seg.size' | 'top.head' | 'fencepost' | 'sbrk';
	/** Its address. */
	address: number;
	/** Its value before. */
	before: number;
	/** Its value after. */
	after: number;
}

/** What a restore at the smallest legal size changes. */
export interface ExtentPlan {
	/** Bytes of the memory the plan was made from. */
	currentBytes: number;
	/** Bytes of the smallest legal memory, the current size when none is smaller. */
	targetBytes: number;
	/** The target in Wasm pages. */
	targetPages: number;
	/** Bytes the restore drops, 0 when the heap cannot shrink. */
	reduction: number;
	/** The words to rewrite, empty when the heap cannot shrink. */
	patches: ExtentPatch[];
	/** The seven consistency checks the plan relies on, each true when it holds. */
	checks: Record<string, boolean>;
}

const view = (memory: Uint8Array) =>
	new DataView(memory.buffer, memory.byteOffset, memory.byteLength);

/**
 * Reads the live allocator state of the whole live memory and returns the smallest legal restored size: the page count at or
 * above the end of static data, the stack, `malloc_state` and the top chunk plus its fencepost.
 * The top chunk starts at the end of the highest live chunk, so it is the binding term in practice.
 * Throws `DerivedError` with code `extent` when the state is not the layout the facts describe
 * (any of the seven checks fails), because a restore at a size the heap does not believe in would
 * let `malloc` carve past the end of memory.
 */
export function planExtent(memory: Uint8Array, facts: DlmallocFacts): ExtentPlan {
	if (memory.length === 0 || memory.length % wasmPage !== 0)
		throw new DerivedError(
			'extent',
			`pass the whole live memory, a whole number of 64 KiB pages, not ${memory.length} bytes`
		);
	const v = view(memory);
	const u32 = (a: number): number => {
		if (a < 0 || a + 4 > memory.length)
			throw new DerivedError('extent', `address ${a} is outside memory`);
		return v.getUint32(a, true);
	};
	const offFootprint = facts.offFootprint ?? 432;
	const top = u32(facts.mstate + facts.offTop);
	const topsize = u32(facts.mstate + facts.offTopsize);
	const topHead = u32(top + 4);
	const segBase = u32(facts.mstate + facts.offSeg);
	const segSize = u32(facts.mstate + facts.offSeg + 4);
	const footprint = u32(facts.mstate + offFootprint);
	const checks = {
		segmentBase: segBase === facts.heapBase,
		segmentEnd: segBase + segSize === facts.brk,
		topEnd: top + topsize + fence === facts.brk,
		topHeader: topHead === (topsize | 1),
		footprint: footprint === segSize,
		fencepost: u32(facts.brk - fenceHeadOffset) === fence,
		topInSegment: top >= segBase && top < segBase + segSize
	};
	const bad = Object.entries(checks)
		.filter(([, ok]) => !ok)
		.map(([name]) => name);
	if (bad.length)
		throw new DerivedError('extent', `allocator state is not as described: ${bad.join(', ')}`);

	const floor = Math.max(facts.dataEnd, facts.stackHigh, facts.mstate + facts.sizeofMstate);
	const need = Math.max(floor, top + fence + minChunk);
	const target = Math.ceil(need / wasmPage) * wasmPage;
	const patches: ExtentPatch[] = [];
	if (target < memory.length) {
		const newTopsize = target - fence - top;
		patches.push(
			{
				field: 'topsize',
				address: facts.mstate + facts.offTopsize,
				before: topsize,
				after: newTopsize
			},
			{
				field: 'footprint',
				address: facts.mstate + offFootprint,
				before: footprint,
				after: target - segBase
			},
			{
				field: 'seg.size',
				address: facts.mstate + facts.offSeg + 4,
				before: segSize,
				after: target - segBase
			},
			{ field: 'top.head', address: top + 4, before: topHead, after: newTopsize | 1 },
			{ field: 'fencepost', address: target - fenceHeadOffset, before: 0, after: fence }
		);
		if (facts.sbrkAddress !== undefined)
			patches.push({
				field: 'sbrk',
				address: facts.sbrkAddress,
				before: facts.brk,
				after: target
			});
	}
	const targetBytes = Math.min(target, memory.length);
	return {
		currentBytes: memory.length,
		targetBytes,
		targetPages: targetBytes / wasmPage,
		reduction: memory.length - targetBytes,
		patches,
		checks
	};
}

/**
 * The image to restore at the planned size: the bytes below the target with every patch applied and
 * the last 40 bytes of the new end zeroed except the fencepost header. Returns a copy; when the plan
 * has no reduction it is a plain copy. Create the memory with `plan.targetPages` pages, copy this
 * in, and run the guest from the same boundary state as before.
 */
export function applyExtent(memory: Uint8Array, plan: ExtentPlan): Uint8Array {
	if (memory.length !== plan.currentBytes)
		throw new DerivedError(
			'extent',
			`plan is for ${plan.currentBytes} bytes, memory has ${memory.length}`
		);
	const out = memory.slice(0, plan.targetBytes);
	if (plan.reduction === 0) return out;
	out.fill(0, plan.targetBytes - fence, plan.targetBytes);
	const v = view(out);
	for (const patch of plan.patches) v.setUint32(patch.address, patch.after, true);
	return out;
}

function leb(value: number, width: number): number[] {
	const out: number[] = [];
	for (let i = 0; i < width; i++) {
		let b = value & 0x7f;
		value = Math.floor(value / 128);
		if (i < width - 1) b |= 0x80;
		out.push(b);
	}
	if (value !== 0)
		throw new DerivedError('module', 'the value needs more bytes than the field has');
	return out;
}

/**
 * Lowers the initial size of the memory a module imports (or defines) to `pages`, in place of a
 * rebuild. The field keeps its byte width, with padding bytes when the new value is shorter, which
 * Wasm allows. This is the two-byte change a guest needs before it can be restored into a memory
 * smaller than its build asked for. Returns a copy.
 */
export function lowerMemoryMinimum(wasm: Uint8Array, pages: number): Uint8Array {
	if (!Number.isInteger(pages) || pages < 0)
		throw new RangeError('pages must be a non-negative integer');
	const out = wasm.slice();
	let at = 8;
	const u32 = (): [number, number] => {
		let value = 0;
		let shift = 0;
		const start = at;
		for (;;) {
			if (at >= out.length) throw new DerivedError('module', 'module ends early');
			const b = out[at++]!;
			value += (b & 0x7f) * 2 ** shift;
			shift += 7;
			if ((b & 0x80) === 0) return [value, at - start];
		}
	};
	const skipLimits = (): void => {
		const flags = out[at++]!;
		u32();
		if (flags & 1) u32();
	};
	const lowerLimits = (): void => {
		const flags = out[at++]!;
		const from = at;
		const [min, width] = u32();
		if (pages > min)
			throw new DerivedError(
				'module',
				`the memory minimum is ${min} pages, not above ${pages}`
			);
		out.set(leb(pages, width), from);
		if (flags & 1) u32();
	};
	while (at < out.length) {
		const id = out[at++]!;
		const [size] = u32();
		const end = at + size;
		if (id === 2) {
			const [count] = u32();
			for (let i = 0; i < count; i++) {
				for (let n = 0; n < 2; n++) {
					const [len] = u32();
					at += len;
				}
				const kind = out[at++]!;
				if (kind === 0) u32();
				else if (kind === 1) {
					at++;
					skipLimits();
				} else if (kind === 2) {
					lowerLimits();
					return out;
				} else if (kind === 3) at += 2;
				else if (kind === 4) {
					at++;
					u32();
				}
			}
		} else if (id === 5) {
			const [count] = u32();
			if (count > 0) {
				lowerLimits();
				return out;
			}
		}
		at = end;
	}
	throw new DerivedError('module', 'the module declares no memory');
}

/**
 * The fields the layout export answers, in call order: `binary[exportName](index)` returns field
 * `LAYOUT_FIELDS[index]` as an unsigned 32-bit value. The default export name is `_layout`.
 */
export const LAYOUT_FIELDS = [
	'heap_base',
	'brk',
	'stack_lo',
	'stack_hi',
	'stack_pointer',
	'mstate',
	'malloc_alignment',
	'data_end',
	'off_top',
	'off_topsize',
	'off_least_addr',
	'off_seg',
	'sizeof_mstate',
	'min_chunk_size',
	'chunk_overhead',
	'chunk_offset'
] as const;

/** The allocator layout a build reports, by field name. */
export type ExtentLayout = Record<(typeof LAYOUT_FIELDS)[number], number>;

/** A plan the restore can apply, with the facts it was made from, or the reason there is none. */
export type ExtentOutcome = { plan: ExtentPlan; facts: DlmallocFacts } | { refused: string };

function layoutFunction(
	binary: object,
	exportName: string
): ((which: number) => number) | undefined {
	const read = (binary as Record<string, unknown>)[exportName];
	if (typeof read !== 'function') return undefined;
	return (which) => (read.call(binary, which) as number) >>> 0;
}

/** The layout a binary reports through its export, or undefined when it exports none. */
export function readLayout(binary: object, exportName = '_layout'): ExtentLayout | undefined {
	const read = layoutFunction(binary, exportName);
	if (!read) return undefined;
	const out = {} as Record<string, number>;
	LAYOUT_FIELDS.forEach((name, which) => {
		out[name] = read(which);
	});
	return out as ExtentLayout;
}

function factsOf(layout: ExtentLayout, sbrkAddress?: number): DlmallocFacts {
	return {
		mstate: layout.mstate,
		offTop: layout.off_top,
		offTopsize: layout.off_topsize,
		offSeg: layout.off_seg,
		// footprint, max_footprint, footprint_limit and mflags sit before the segment record
		offFootprint: layout.off_seg - 16,
		sizeofMstate: layout.sizeof_mstate,
		heapBase: layout.heap_base,
		brk: layout.brk,
		dataEnd: layout.data_end,
		stackHigh: layout.stack_hi,
		sbrkAddress
	};
}

/**
 * The address of the word `sbrk` keeps its break in, or how many candidates there were. Every
 * aligned word below the heap base that equals the break is a candidate. One is confirmed when a
 * write of a different break there changes what the export reports. The probe write is undone.
 */
export function findSbrkWord(
	binary: object,
	heap: Uint8Array,
	layout: ExtentLayout,
	exportName = '_layout'
): { address?: number; candidates: number; confirmed: number } {
	const read = layoutFunction(binary, exportName);
	const view = new DataView(heap.buffer, heap.byteOffset, heap.byteLength);
	const confirmed: number[] = [];
	let candidates = 0;
	for (let at = 0; read && at + 4 <= layout.heap_base; at += 4) {
		if (view.getUint32(at, true) !== layout.brk) continue;
		candidates++;
		view.setUint32(at, layout.brk + wasmPage, true);
		try {
			if (read(1) === layout.brk + wasmPage) confirmed.push(at);
		} finally {
			view.setUint32(at, layout.brk, true);
		}
	}
	return {
		address: confirmed.length === 1 ? confirmed[0] : undefined,
		candidates,
		confirmed: confirmed.length
	};
}

/**
 * Plans the smallest legal memory for the live heap from the binary's layout export, or says why
 * there is none. A binary with no export is refused rather than guessed at. `heap` is the whole
 * live memory.
 */
export function planExtentFromBinary(
	binary: object,
	heap: Uint8Array,
	exportName = '_layout'
): ExtentOutcome {
	const layout = readLayout(binary, exportName);
	if (!layout) return { refused: 'no layout export' };
	const sbrk = findSbrkWord(binary, heap, layout, exportName);
	if (sbrk.address === undefined)
		return {
			refused: `sbrk word not unique (${sbrk.confirmed} confirmed of ${sbrk.candidates})`
		};
	const facts = factsOf(layout, sbrk.address);
	try {
		return { plan: planExtent(heap, facts), facts };
	} catch (e) {
		return { refused: `checks failed: ${failedChecks(e)}` };
	}
}

/**
 * Checks a restored heap against the binary's layout: the break sits at `targetPages` and the
 * allocator checks hold. Returns the reason it does not, or undefined.
 */
export function verifyExtentFromBinary(
	binary: object,
	heap: Uint8Array,
	targetPages: number,
	exportName = '_layout'
): string | undefined {
	const layout = readLayout(binary, exportName);
	if (!layout) return 'no layout export';
	if (layout.brk !== targetPages * wasmPage)
		return `break is ${layout.brk}, the image is ${targetPages * wasmPage}`;
	try {
		planExtent(heap, factsOf(layout));
	} catch (e) {
		return `checks failed: ${failedChecks(e)}`;
	}
	return undefined;
}

function failedChecks(e: unknown): string {
	const text = e instanceof Error ? e.message : String(e);
	const at = text.indexOf('described: ');
	return at < 0 ? text : text.slice(at + 'described: '.length);
}
