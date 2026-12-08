import binaryen from 'binaryen';
import { expect, test } from 'vitest';
import * as derived from '../../../../src/derived.ts';
import { memoryDerivedCheckpointStore } from '../../../../src/derived/checkpoint.ts';
import {
	createSwap,
	translateModule,
	type Swap,
	type TouchTrace
} from '../../../../src/derived/swap/index.ts';
import {
	loadPagedCheckpoint,
	savePagedCheckpoint
} from '../../../../src/memory/paged-continuation.ts';
import * as swapEntry from '../../../../src/swap.ts';

const PAGE = 65536;
const HEAP = 4 * PAGE;
const SPAN = 24 * PAGE;
const MEMORY_PAGES = 40;
const STEPS = 2000;

// the table takes physical pages 0 to 3, identity pages are 0 to 3, the heap is logical pages 4 to 27
// and the frames are physical pages 4 to 27
const layout = {
	tableBase: 0,
	identity: [[0, 4]] as [number, number][],
	heapStart: 4,
	frameRuns: [[4, 28]] as [number, number][]
};

// a guest that reads and rewrites bytes of the heap at xorshift addresses and returns the sum it read
const WAT = `(module
	(import "env" "memory" (memory ${MEMORY_PAGES} ${MEMORY_PAGES}))
	(global $sp (mut i32) (i32.const 262144))
	(func (export "run") (param $n i32) (result i32)
		(local $i i32) (local $a i32) (local $v i32) (local $x i32) (local $acc i32)
		(local.set $x (i32.const 2463534242))
		(block $done
			(loop $top
				(br_if $done (i32.ge_u (local.get $i) (local.get $n)))
				(local.set $x (i32.xor (local.get $x) (i32.shl (local.get $x) (i32.const 13))))
				(local.set $x (i32.xor (local.get $x) (i32.shr_u (local.get $x) (i32.const 17))))
				(local.set $x (i32.xor (local.get $x) (i32.shl (local.get $x) (i32.const 5))))
				(local.set $a (i32.add (i32.const ${HEAP}) (i32.rem_u (local.get $x) (i32.const ${SPAN}))))
				(local.set $v (i32.load8_u (local.get $a)))
				(local.set $acc (i32.add (local.get $acc) (local.get $v)))
				(i32.store8 (local.get $a) (i32.add (local.get $v) (i32.const 1)))
				(local.set $i (i32.add (local.get $i) (i32.const 1)))
				(br $top)))
		(local.get $acc))
)`;

function guestBytes(): Uint8Array {
	const mod = binaryen.parseText(WAT);
	mod.setFeatures(binaryen.Features.MVP);
	const bytes = mod.emitBinary();
	mod.dispose();
	return bytes;
}

const wasm = guestBytes();

// the untranslated guest on plain memory: the reference result and heap bytes
function native() {
	const memory = new WebAssembly.Memory({ initial: MEMORY_PAGES, maximum: MEMORY_PAGES });
	const instance = new WebAssembly.Instance(new WebAssembly.Module(new Uint8Array(wasm)), {
		env: { memory }
	});
	const run = instance.exports.run as (n: number) => number;
	return { memory, result: run(STEPS) };
}

// the translated guest instantiated on a swap's imports
function start(bytes: Uint8Array, swap: Swap) {
	const instance = new WebAssembly.Instance(
		new WebAssembly.Module(new Uint8Array(bytes)),
		swap.imports
	);
	return instance.exports.run as (n: number) => number;
}

test('a translated guest under createSwap with fewer frames than pages returns the native result', async () => {
	const expected = native();
	const { bytes } = await translateModule(wasm, { tableBase: layout.tableBase });
	const memory = new WebAssembly.Memory({ initial: MEMORY_PAGES, maximum: MEMORY_PAGES });
	const swap = createSwap({ memory, layout, frames: 4 });
	const run = start(bytes, swap);

	expect(run(STEPS)).toBe(expected.result);
	expect(swap.pager.stats.hard).toBeGreaterThan(0);
	expect(swap.pager.stats.evictions).toBeGreaterThan(0);
	expect(swap.heap.read(HEAP, SPAN)).toEqual(new Uint8Array(expected.memory.buffer, HEAP, SPAN));
});

test('residency lists each term and the sum is the total', async () => {
	const { bytes } = await translateModule(wasm, { tableBase: layout.tableBase });
	const memory = new WebAssembly.Memory({ initial: MEMORY_PAGES, maximum: MEMORY_PAGES });
	const swap = createSwap({ memory, layout, frames: 4 });
	start(bytes, swap)(STEPS);

	const r = swap.residency();
	expect(r.frames).toBe(4 * PAGE);
	expect(r.translationTable).toBe(4 * PAGE);
	expect(r.writeTable).toBe(0);
	expect(r.identityPages).toBe(4 * PAGE);
	expect(r.stores).toBe(swap.store.residentBytes);
	expect(r.stores).toBeGreaterThan(0);
	expect(r.total).toBe(r.frames + r.translationTable + r.identityPages + r.stores);
	expect(r.linearMemoryBytes).toBe(MEMORY_PAGES * PAGE);
	expect(r.notCounted).toContain('compiled module code');
});

test('a swapped guest saves and loads through a derived checkpoint store', async () => {
	const { bytes } = await translateModule(wasm, { tableBase: layout.tableBase });
	const first = createSwap({
		memory: new WebAssembly.Memory({ initial: MEMORY_PAGES, maximum: MEMORY_PAGES }),
		layout,
		frames: 4
	});
	start(bytes, first)(STEPS);
	const before = first.heap.read(HEAP, SPAN);
	const store = memoryDerivedCheckpointStore();
	savePagedCheckpoint(store, first.guest);

	const second = createSwap({
		memory: new WebAssembly.Memory({ initial: MEMORY_PAGES, maximum: MEMORY_PAGES }),
		layout,
		frames: 4
	});
	expect(loadPagedCheckpoint(store, second.guest)).toBeDefined();
	expect(second.heap.read(HEAP, SPAN)).toEqual(before);
});

test('plan replays the trace per frame count and marks the fit', () => {
	// two passes over 24 pages, one 4-byte read per page, no writes (flags hold the width in bits 1 and up)
	const pages = 24;
	const addresses = new Uint32Array(pages * 2);
	for (let i = 0; i < addresses.length; i++) addresses[i] = (4 + (i % pages)) * PAGE;
	const trace: TouchTrace = {
		pageShift: 16,
		count: addresses.length,
		addresses,
		flags: new Uint8Array(addresses.length).fill(4 << 1),
		distinct: pages
	};
	const swap = createSwap({
		memory: new WebAssembly.Memory({ initial: MEMORY_PAGES, maximum: MEMORY_PAGES }),
		layout,
		frames: 4
	});
	const plan = swap.plan(trace, { frames: [4, 24], limitBytes: 64 * 1024 * 1024, fixedBytes: 0 });

	expect(plan.rows.map((row) => row.frames)).toEqual([4, 24]);
	expect(plan.rows[0]!.evictions).toBeGreaterThan(0);
	expect(plan.rows[1]!.evictions).toBe(0);
	expect(plan.rows.every((row) => row.fits)).toBe(true);
});

test('the ./swap subpath and ./derived export the same bindings', () => {
	expect(swapEntry.createSwap).toBe(createSwap);
	expect(derived.createSwap).toBe(createSwap);
	expect(derived.swapPoolStore).toBe(swapEntry.swapPoolStore);
	expect(derived.translateModule).toBe(swapEntry.translateModule);
});
