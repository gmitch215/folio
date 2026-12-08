import binaryen from 'binaryen';
import {
	LogicalHeap,
	Pager,
	type Layout,
	type PageStore
} from '../../../../src/derived/swap/index.ts';

export const PAGE = 65536;
export const HEAP_PAGE = 16;
export const HEAP = HEAP_PAGE * PAGE;
export const HEAP_PAGES = 6;
export const SPAN = HEAP_PAGES * PAGE;
export const MEMORY_PAGES = HEAP_PAGE + HEAP_PAGES;
export const TABLE = 4 * PAGE;
export const WRITE_TABLE = 12 * PAGE;

// tables at pages 4 and 12, everything below the heap identity, heap pages 16 to 21, frames from 16
export function layout(frames: number, dirty = false, runPages = frames): Layout {
	return {
		tableBase: TABLE,
		...(dirty ? { writeTableBase: WRITE_TABLE } : {}),
		identity: [[0, HEAP_PAGE]],
		heapStart: HEAP_PAGE,
		frameRuns: [[HEAP_PAGE, HEAP_PAGE + runPages]]
	};
}

/**
 * A guest with a hot loop (`run`) and a cold helper (`bump`). All state sits in memory at 64 (seed,
 * step counter, sum), so a run can stop and a second instance can carry on. A data segment at 1024
 * holds the seed that `setup` copies in.
 */
export function guest(): Uint8Array {
	const wat = `(module
		(import "env" "memory" (memory ${MEMORY_PAGES} ${MEMORY_PAGES}))
		(global $sp (mut i32) (i32.const 0))
		(data (i32.const 1024) "\\0d\\f5\\c3\\7a")
		(func $bump (param $a i32) (param $d i32)
			(i32.store8 (local.get $a) (i32.add (i32.load8_u (local.get $a)) (local.get $d))))
		(func (export "setup") (local $s i32)
			(local.set $s (i32.const 64))
			(i32.store (local.get $s) (i32.load (i32.const 1024)))
			(i32.store offset=4 (local.get $s) (i32.const 0))
			(i32.store offset=8 (local.get $s) (i32.const 0)))
		(func $run (export "run") (param $n i32) (local $s i32) (local $x i32) (local $a i32) (local $i i32) (local $end i32)
			(local.set $s (i32.const 64))
			(local.set $x (i32.load (local.get $s)))
			(local.set $i (i32.load offset=4 (local.get $s)))
			(local.set $end (i32.add (local.get $i) (local.get $n)))
			(loop $top
				(if (i32.lt_u (local.get $i) (local.get $end))
					(then
						(local.set $x (i32.xor (local.get $x) (i32.shl (local.get $x) (i32.const 13))))
						(local.set $x (i32.xor (local.get $x) (i32.shr_u (local.get $x) (i32.const 17))))
						(local.set $x (i32.xor (local.get $x) (i32.shl (local.get $x) (i32.const 5))))
						(local.set $a (i32.add (i32.const ${HEAP}) (i32.rem_u (local.get $x) (i32.const ${SPAN}))))
						(i32.store offset=8 (local.get $s)
							(i32.add (i32.load offset=8 (local.get $s)) (i32.load8_u (local.get $a))))
						(call $bump (local.get $a) (i32.add (i32.and (local.get $i) (i32.const 255)) (i32.const 1)))
						(local.set $i (i32.add (local.get $i) (i32.const 1)))
						(br $top))))
			(i32.store (local.get $s) (local.get $x))
			(i32.store offset=4 (local.get $s) (local.get $i)))
		(func (export "sum") (result i32) (i32.load (i32.const 72))))`;
	binaryen.setDebugInfo(true);
	const mod = binaryen.parseText(wat);
	mod.setFeatures(binaryen.Features.MVP);
	const bytes = mod.emitBinary();
	mod.dispose();
	return bytes;
}

export interface GuestExports {
	setup(): void;
	run(n: number): void;
	sum(): number;
	folio_init_data?: () => void;
}

export function memory() {
	return new WebAssembly.Memory({ initial: MEMORY_PAGES, maximum: MEMORY_PAGES });
}

export function instantiate(
	bytes: Uint8Array,
	mem: WebAssembly.Memory,
	imports: Record<string, unknown> = {}
) {
	const instance = new WebAssembly.Instance(new WebAssembly.Module(bytes as BufferSource), {
		env: { memory: mem },
		...imports
	});
	return instance.exports as unknown as GuestExports;
}

// the host imports of a module run before any pager exists: every page reads as identity, none misses
export const lateImports = {
	folio: {
		slow() {
			throw new Error('slow call before the pager exists');
		},
		slow_w() {
			throw new Error('slow_w call before the pager exists');
		},
		stack_miss() {
			throw new Error('stack_miss before the pager exists');
		}
	}
};

// the state page and the heap, which is what a native run and a paged run must agree on
export function stateAndHeap(mem: WebAssembly.Memory): Uint8Array {
	const out = new Uint8Array(PAGE + SPAN);
	out.set(new Uint8Array(mem.buffer, 0, PAGE));
	out.set(new Uint8Array(mem.buffer, HEAP, SPAN), PAGE);
	return out;
}

export function pagedStateAndHeap(pager: Pager): Uint8Array {
	const heap = new LogicalHeap(pager);
	const out = new Uint8Array(PAGE + SPAN);
	out.set(heap.read(0, PAGE));
	out.set(heap.read(HEAP, SPAN), PAGE);
	return out;
}

export function mapStore(): PageStore & { pages: Map<number, Uint8Array> } {
	const pages = new Map<number, Uint8Array>();
	return {
		pages,
		get storedBytes() {
			return pages.size * PAGE;
		},
		read(page, into) {
			const held = pages.get(page);
			if (held) into.set(held);
			else into.fill(0);
		},
		write(page, bytes) {
			pages.set(page, bytes.slice());
		}
	};
}

// native reference: the original module, setup, then n steps in one go
export function nativeRun(bytes: Uint8Array, n: number) {
	const mem = memory();
	const exports = instantiate(bytes, mem);
	exports.setup();
	exports.run(n);
	return { sum: exports.sum(), image: stateAndHeap(mem) };
}
