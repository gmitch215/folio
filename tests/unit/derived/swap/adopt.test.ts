import { expect, test } from 'vitest';
import { Pager, translateModule } from '../../../../src/derived/swap/index.ts';
import {
	guest,
	HEAP,
	HEAP_PAGE,
	HEAP_PAGES,
	instantiate,
	lateImports,
	layout,
	mapStore,
	memory,
	nativeRun,
	pagedStateAndHeap,
	SPAN,
	stateAndHeap,
	TABLE
} from './guest.ts';

const FIRST = 1500;
const REST = 2500;

// native up to FIRST steps on the original module, then a pager adopts the heap and a translated
// instance over the same memory carries on; the state of the guest sits in memory, so nothing else moves
async function lateEscalation(frames: number, dirty: boolean, shape: 'call' | 'hybrid') {
	const bytes = guest();
	const mem = memory();
	const native = instantiate(bytes, mem);
	native.setup();
	native.run(FIRST);

	const options = {
		tableBase: TABLE,
		passiveData: true,
		dirty,
		writeTableBase: dirty ? 12 * 65536 : undefined
	};
	const { bytes: wasm } = await translateModule(
		bytes,
		shape === 'hybrid'
			? { ...options, shape, hot: new Set(['run']), idtop: HEAP }
			: { ...options, shape }
	);
	const store = mapStore();
	const pager = new Pager({
		memory: mem,
		layout: layout(frames, dirty, HEAP_PAGES),
		frames,
		store,
		logicalBytes: HEAP + SPAN
	});
	pager.adopt(HEAP_PAGE, HEAP_PAGE + HEAP_PAGES);
	const exports = instantiate(wasm, mem, pager.imports);
	exports.run(REST);
	return { sum: exports.sum(), image: pagedStateAndHeap(pager), pager, store };
}

for (const shape of ['call', 'hybrid'] as const)
	for (const dirty of [false, true]) {
		test(`late escalation, ${shape} shape, dirty ${dirty}: frames cover the range`, async () => {
			const reference = nativeRun(guest(), FIRST + REST);
			const run = await lateEscalation(HEAP_PAGES, dirty, shape);
			expect(run.sum).toBe(reference.sum);
			expect(run.image).toEqual(reference.image);
			// every adopted page is resident and dirty, so no page was filled from the store
			expect(run.pager.counts.hard).toBe(0);
			expect(run.pager.counts.evictions).toBe(0);
			run.pager.flush();
			expect(run.store.pages.size).toBe(HEAP_PAGES);
		});

		test(`late escalation, ${shape} shape, dirty ${dirty}: fewer frames than pages evict`, async () => {
			const reference = nativeRun(guest(), FIRST + REST);
			const run = await lateEscalation(3, dirty, shape);
			expect(run.sum).toBe(reference.sum);
			expect(run.image).toEqual(reference.image);
			// three pages went to the store at adopt, and the continued run faulted and evicted
			expect(run.pager.counts.hard).toBeGreaterThan(0);
			expect(run.pager.counts.evictions).toBeGreaterThan(0);
		});
	}

test('a late-escalated run without adopt loses the native heap', async () => {
	// the same flow with the adopt call left out: the pager reads every page as zeros
	const bytes = guest();
	const mem = memory();
	const native = instantiate(bytes, mem);
	native.setup();
	native.run(FIRST);
	const { bytes: wasm } = await translateModule(bytes, { tableBase: TABLE, passiveData: true });
	const pager = new Pager({
		memory: mem,
		layout: layout(HEAP_PAGES),
		frames: HEAP_PAGES,
		store: mapStore(),
		logicalBytes: HEAP + SPAN
	});
	const exports = instantiate(wasm, mem, pager.imports);
	exports.run(REST);
	expect(pagedStateAndHeap(pager)).not.toEqual(nativeRun(bytes, FIRST + REST).image);
});

test('the same module runs native on a zero table, before any pager', async () => {
	const bytes = guest();
	const { bytes: wasm } = await translateModule(bytes, { tableBase: TABLE, passiveData: true });
	const mem = memory();
	const exports = instantiate(wasm, mem, lateImports);
	exports.folio_init_data!();
	exports.setup();
	exports.run(FIRST);
	const reference = nativeRun(bytes, FIRST);
	expect(exports.sum()).toBe(reference.sum);
	expect(stateAndHeap(mem)).toEqual(reference.image);
});
