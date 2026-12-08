import { TranslationMiss } from './host.ts';
import { Pager, physicalPagesFor, type Layout, type PageStore, type PagerStats } from './pager.ts';

/** Every access a traced module made, in program order. */
export interface TouchTrace {
	pageShift: number;
	count: number;
	/** the effective address of each access */
	addresses: Uint32Array;
	/** bit 0 is the write bit, bits 1 and up the access width in bytes */
	flags: Uint8Array;
	/** distinct pages touched, the second page of a crossing access included */
	distinct: number;
}

/**
 * Collects the `folio.touch` calls of a module translated with `trace`. Every call is kept, so a
 * replay sees the order the module used.
 */
export class TouchRecorder {
	readonly imports: WebAssembly.Imports;
	private addresses = new Uint32Array(1 << 16);
	private flags = new Uint8Array(1 << 16);
	private count = 0;
	private readonly pageShift: number;

	constructor(options: { pageShift?: number } = {}) {
		this.pageShift = options.pageShift ?? 16;
		const touch = (address: number, width: number, write: number): number => {
			if (this.count === this.addresses.length) this.grow();
			this.addresses[this.count] = address >>> 0;
			this.flags[this.count] = (write ? 1 : 0) | (width << 1);
			this.count++;
			return 0;
		};
		const stackMiss = (pointer: number): void => {
			throw new TranslationMiss(pointer >>> 0, 0, 'stack window');
		};
		this.imports = { folio: { touch, stack_miss: stackMiss } };
	}

	private grow() {
		const addresses = new Uint32Array(this.addresses.length * 2);
		addresses.set(this.addresses);
		this.addresses = addresses;
		const flags = new Uint8Array(this.flags.length * 2);
		flags.set(this.flags);
		this.flags = flags;
	}

	finish(): TouchTrace {
		const seen = new Uint8Array(2 ** (32 - this.pageShift));
		let distinct = 0;
		for (let i = 0; i < this.count; i++) {
			const address = this.addresses[i]!;
			const width = this.flags[i]! >>> 1;
			const first = address >>> this.pageShift;
			const last = (address + width - 1) >>> this.pageShift;
			for (let p = first; p <= last; p++)
				if (!seen[p]) {
					seen[p] = 1;
					distinct++;
				}
		}
		return {
			pageShift: this.pageShift,
			count: this.count,
			addresses: this.addresses.slice(0, this.count),
			flags: this.flags.slice(0, this.count),
			distinct
		};
	}
}

export interface ReplayOptions {
	frames: number;
	layout: Layout;
}

/**
 * Drives a real `Pager` through a trace. The store keeps nothing: reads fill zeros and writes are
 * dropped. Each write touch adds one to the byte it names, so the pager sees a change and writes
 * the page back. A guest whose writes leave the bytes unchanged therefore replays more writebacks
 * than it makes. With a write table (`layout.writeTableBase`) the pager marks dirty pages itself,
 * so that case is exact. Stats count the same faults the translated module takes.
 */
export function replayTrace(trace: TouchTrace, options: ReplayOptions): PagerStats {
	const { layout, frames } = options;
	const shift = layout.pageShift ?? 16;
	if (shift !== trace.pageShift)
		throw new RangeError(
			`folio.trace: trace pages are 2^${trace.pageShift}, layout 2^${shift}`
		);
	let top = 0;
	for (let i = 0; i < trace.count; i++) {
		const last = (trace.addresses[i]! + (trace.flags[i]! >>> 1) - 1) >>> shift;
		if (last > top) top = last;
	}
	const memory = new WebAssembly.Memory({ initial: physicalPagesFor(layout, frames) });
	const store: PageStore = {
		storedBytes: 0,
		read: (_page, into) => into.fill(0),
		write: () => {}
	};
	const pager = new Pager({
		memory,
		layout,
		frames,
		store,
		logicalBytes: (top + 1) * 2 ** shift
	});
	const bytes = new Uint8Array(memory.buffer);
	for (let i = 0; i < trace.count; i++) {
		const address = trace.addresses[i]!;
		const flags = trace.flags[i]!;
		const write = (flags & 1) === 1;
		const delta = pager.touch(address, flags >>> 1, write);
		if (write) {
			const at = (address + delta) >>> 0;
			bytes[at] = (bytes[at]! + 1) & 0xff;
		}
	}
	return pager.counts;
}

export interface FaultRow {
	frames: number;
	hard: number;
	soft: number;
	evictions: number;
	writebacks: number;
	/** evictions per distinct page */
	thrash: number;
}

/** One replay per frame count. */
export function faultCurve(
	trace: TouchTrace,
	frames: number[],
	options: { layout: Layout }
): FaultRow[] {
	return frames.map((n) => {
		const stats = replayTrace(trace, { frames: n, layout: options.layout });
		return {
			frames: n,
			hard: stats.hard,
			soft: stats.soft,
			evictions: stats.evictions,
			writebacks: stats.writebacks,
			thrash: trace.distinct ? stats.evictions / trace.distinct : 0
		};
	});
}

export interface WorkingSet {
	p50: number;
	p90: number;
	max: number;
	distinct: number;
}

/**
 * Distinct pages in each window of `window` consecutive accesses, summarised by nearest rank. A trace
 * shorter than the window counts as one window.
 */
export function workingSet(trace: TouchTrace, window: number): WorkingSet {
	if (!Number.isInteger(window) || window < 1)
		throw new RangeError('folio.trace: window must be >= 1');
	const shift = trace.pageShift;
	const counts = new Map<number, number>();
	const firstOf = new Uint32Array(window);
	const lastOf = new Uint32Array(window);
	const add = (p: number) => counts.set(p, (counts.get(p) ?? 0) + 1);
	const drop = (p: number) => {
		const c = counts.get(p)! - 1;
		if (c) counts.set(p, c);
		else counts.delete(p);
	};
	const values: number[] = [];
	const n = trace.count;
	for (let i = 0; i < n; i++) {
		const slot = i % window;
		if (i >= window) {
			drop(firstOf[slot]!);
			if (lastOf[slot] !== firstOf[slot]) drop(lastOf[slot]!);
		}
		const address = trace.addresses[i]!;
		const first = address >>> shift;
		const last = (address + (trace.flags[i]! >>> 1) - 1) >>> shift;
		firstOf[slot] = first;
		lastOf[slot] = last;
		add(first);
		if (last !== first) add(last);
		if (i >= window - 1) values.push(counts.size);
	}
	if (n > 0 && n < window) values.push(counts.size);
	if (!values.length) return { p50: 0, p90: 0, max: 0, distinct: trace.distinct };
	const sorted = Float64Array.from(values).sort();
	const pick = (q: number) => sorted[Math.max(0, Math.ceil(q * sorted.length) - 1)]!;
	return {
		p50: pick(0.5),
		p90: pick(0.9),
		max: sorted[sorted.length - 1]!,
		distinct: trace.distinct
	};
}
