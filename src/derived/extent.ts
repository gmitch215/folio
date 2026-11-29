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
