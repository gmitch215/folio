import type { PagedGuest } from '../../memory/paged-continuation.ts';
import { LogicalHeap, Pager, physicalPagesFor, type Layout } from './pager.ts';
import { planSwap, type SwapCosts, type SwapPlan } from './plan.ts';
import { swapResidency, type SwapResidency } from './residency.ts';
import { swapPoolStore, type SwapStore } from './stores.ts';
import { faultCurve, type TouchTrace } from './trace.ts';

export interface SwapOptions {
	/** Guest memory the translated module imports as `env.memory`. Default: a new memory sized for the layout. */
	memory?: WebAssembly.Memory;
	/** Identity pages, the translation table, the heap range and the frame runs. */
	layout: Layout;
	/** Frames the pager keeps in guest memory. */
	frames: number;
	/** Size of the logical heap in bytes. Default: the memory size. */
	logicalBytes?: number;
	/** Where evicted pages go. Default: `swapPoolStore()`. */
	store?: SwapStore;
	/** Take a CRC when a page turns dirty and write it back only if it changed. Needs a write table. */
	verify?: boolean;
	/** Never move or evict a mapped page, so agents can share the memory. Default: true on a shared memory. */
	pinned?: boolean;
}

export interface SwapPlanOptions {
	/** Frame counts to plan. Each one must fit the layout's frame runs. */
	frames: number[];
	/** Memory budget in bytes. */
	limitBytes: number;
	/** Bytes outside frames and tables. */
	fixedBytes: number;
	/** Model costs, see `SwapCosts`. */
	costs?: Partial<SwapCosts>;
}

export interface Swap {
	/** Guest memory: identity pages, the translation table, the write table and the frames. */
	readonly memory: WebAssembly.Memory;
	readonly pager: Pager;
	readonly store: SwapStore;
	/** Host views over the logical address space. */
	readonly heap: LogicalHeap;
	/** Imports for a module from `translateModule`: `env.memory` and the pager's `folio` calls. */
	readonly imports: WebAssembly.Imports;
	/** The pager as a `PagedGuest`, for `runPagedSlice` and `savePagedCheckpoint`. */
	readonly guest: PagedGuest;
	/** Bytes held, by term. */
	residency(): SwapResidency;
	/** Faults, thrash and fit per frame count, replayed from a touch trace. */
	plan(trace: TouchTrace, options: SwapPlanOptions): SwapPlan;
}

/** The pager, its store and the host views of one translated module. */
export function createSwap(options: SwapOptions): Swap {
	const { layout, frames } = options;
	const memory =
		options.memory ?? new WebAssembly.Memory({ initial: physicalPagesFor(layout, frames) });
	const store = options.store ?? swapPoolStore();
	const pager = new Pager({
		memory,
		layout,
		frames,
		store,
		logicalBytes: options.logicalBytes ?? memory.buffer.byteLength,
		verify: options.verify,
		pinned: options.pinned
	});
	return {
		memory,
		pager,
		store,
		heap: new LogicalHeap(pager),
		imports: { env: { memory }, folio: pager.imports.folio },
		guest: pager,
		residency: () => swapResidency({ memory, pager, stores: [store] }),
		plan: (trace, plan) =>
			planSwap({
				trace,
				frames: plan.frames,
				limitBytes: plan.limitBytes,
				fixedBytes: plan.fixedBytes,
				costs: plan.costs,
				faultCurve: faultCurve(trace, plan.frames, { layout })
			})
	};
}
