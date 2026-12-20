import binaryen from 'binaryen';
import { expect, test } from 'vitest';
import { initTable, translationHost, TranslationMiss } from '../../../../src/derived/swap/host.ts';
import {
	LogicalHeap,
	Pager,
	translateModule,
	TranslateRefusal
} from '../../../../src/derived/swap/index.ts';
import {
	guest,
	TABLE as GUEST_TABLE,
	WRITE_TABLE as GUEST_WRITE_TABLE,
	HEAP,
	instantiate,
	lateImports,
	layout,
	mapStore,
	memory,
	MEMORY_PAGES,
	nativeRun,
	pagedStateAndHeap,
	SPAN,
	stateAndHeap
} from './guest.ts';

const PAGE = 65536;
const TABLE = 0;
const WRITE_TABLE = 4 * PAGE;

function assemble(body: string) {
	const wat = `(module (import "env" "memory" (memory 8 8)) (global $sp (mut i32) (i32.const 262144)) ${body})`;
	const mod = binaryen.parseText(wat);
	mod.setFeatures(binaryen.Features.MVP | binaryen.Features.BulkMemory);
	const bytes = mod.emitBinary();
	mod.dispose();
	return bytes;
}

const copy = assemble(`
	(func (export "load") (param $p i32) (result i32)
		(i32.load (local.get $p)))
	(func (export "store") (param $p i32) (param $v i32)
		(i32.store (local.get $p) (local.get $v)))`);

test('trace and dirty are exclusive', async () => {
	await expect(
		translateModule(copy, {
			tableBase: TABLE,
			trace: true,
			dirty: true,
			writeTableBase: WRITE_TABLE
		})
	).rejects.toThrow('trace and dirty are exclusive');
});

test('trace needs the call shape', async () => {
	await expect(
		translateModule(copy, { tableBase: TABLE, trace: true, shape: 'inline' })
	).rejects.toBeInstanceOf(TranslateRefusal);
});

test('hybrid needs hot and idtop, refuses trace, and hot or idtop need hybrid', async () => {
	await expect(translateModule(copy, { tableBase: TABLE, shape: 'hybrid' })).rejects.toThrow(
		'hybrid needs hot and idtop'
	);
	await expect(
		translateModule(copy, {
			tableBase: TABLE,
			shape: 'hybrid',
			hot: new Set(),
			idtop: 0,
			trace: true
		})
	).rejects.toThrow('trace and hybrid are exclusive');
	await expect(translateModule(copy, { tableBase: TABLE, idtop: 0 })).rejects.toThrow(
		'need shape hybrid'
	);
	await expect(
		translateModule(copy, {
			tableBase: TABLE,
			shape: 'hybrid',
			hot: new Set(['nope']),
			idtop: 0
		})
	).rejects.toThrow('hot function not in module: nope');
	await expect(
		translateModule(copy, { tableBase: TABLE, shape: 'hybrid', hot: new Set(), idtop: -1 })
	).rejects.toThrow('idtop must be an integer');
});

test('hybrid output validates, matches native, and reports its access mix', async () => {
	const bytes = guest();
	const hot = new Set(['run']);
	const idtop = HEAP;
	const result = await translateModule(bytes, {
		tableBase: GUEST_TABLE,
		shape: 'hybrid',
		hot,
		idtop
	});
	expect(WebAssembly.validate(result.bytes as BufferSource)).toBe(true);
	expect(result.imports).toEqual(['folio.slow', 'folio.stack_miss']);
	// cold: setup's three stores through a pointer local and bump's load and store
	expect(result.stats.inlineSites).toBeGreaterThan(0);
	expect(result.stats.callSites).toBe(5);
	expect(result.stats.idtopSites).toBeGreaterThan(0);
	const call = await translateModule(bytes, { tableBase: GUEST_TABLE });
	expect(result.stats.sites.checked + result.stats.idtopSites).toBe(call.stats.sites.checked);
	expect(result.stats.inlineSites + result.stats.callSites).toBe(result.stats.sites.checked);

	// every page identity-mapped, as before a pager exists: results and memory equal native
	const reference = nativeRun(bytes, 5000);
	const mem = memory();
	const exports = instantiate(result.bytes, mem, lateImports);
	exports.setup();
	exports.run(5000);
	expect(exports.sum()).toBe(reference.sum);
	expect(stateAndHeap(mem)).toEqual(reference.image);
});

test('hybrid on a real pager equals native with and without an identity region', async () => {
	const bytes = guest();
	const reference = nativeRun(bytes, 4000);
	for (const idtop of [HEAP, 0]) {
		const { bytes: wasm } = await translateModule(bytes, {
			tableBase: GUEST_TABLE,
			shape: 'hybrid',
			hot: new Set(['run']),
			idtop
		});
		const mem = memory();
		const store = mapStore();
		const pager = new Pager({
			memory: mem,
			layout: layout(3),
			frames: 3,
			store,
			logicalBytes: HEAP + SPAN
		});
		const exports = instantiate(wasm, mem, pager.imports);
		exports.setup();
		exports.run(4000);
		expect(exports.sum()).toBe(reference.sum);
		expect(pagedStateAndHeap(pager)).toEqual(reference.image);
		expect(pager.counts.evictions).toBeGreaterThan(0);
	}
});

test('passiveData makes the segments passive behind folio_init_data', async () => {
	const bytes = guest();
	const flagged = await translateModule(bytes, { tableBase: GUEST_TABLE, passiveData: true });
	expect(WebAssembly.validate(flagged.bytes as BufferSource)).toBe(true);

	const plain = await translateModule(bytes, { tableBase: GUEST_TABLE });
	const reference = nativeRun(bytes, 3000);
	const run = (translated: Uint8Array, init: boolean) => {
		const mem = memory();
		const exports = instantiate(translated, mem, lateImports);
		if (init) exports.folio_init_data!();
		exports.setup();
		exports.run(3000);
		return { sum: exports.sum(), image: stateAndHeap(mem) };
	};
	const withInit = run(flagged.bytes, true);
	expect(withInit.sum).toBe(reference.sum);
	expect(withInit.image).toEqual(reference.image);
	expect(run(plain.bytes, false)).toEqual(withInit);
	// without the init the seed segment never lands, so the run differs
	expect(run(flagged.bytes, false).sum).not.toBe(reference.sum);

	// the memory.init lives only in folio_init_data
	const text = readText(flagged.bytes);
	const outside = text
		.split(/\n \(func /)
		.filter((fn) => !fn.startsWith('$folio_init_data'))
		.join('\n');
	expect(text).toContain('memory.init');
	expect(outside).not.toContain('memory.init');
	expect(readText(plain.bytes)).not.toContain('memory.init');

	// a second call traps, because the segments were dropped
	const mem = memory();
	const exports = instantiate(flagged.bytes, mem, lateImports);
	exports.folio_init_data!();
	expect(() => exports.folio_init_data!()).toThrow();
});

test('passiveData refuses a name clash and a non-constant segment offset', async () => {
	const clash = assemble(`
		(func (export "folio_init_data"))
		(func (export "load") (param $p i32) (result i32) (i32.load (local.get $p)))`);
	await expect(translateModule(clash, { tableBase: TABLE, passiveData: true })).rejects.toThrow(
		'folio_init_data already exists'
	);
	const text = `(module (import "env" "memory" (memory 8 8)) (import "env" "base" (global $b i32))
		(global $sp (mut i32) (i32.const 0)) (data (global.get $b) "ab")
		(func (export "load") (param $p i32) (result i32) (i32.load (local.get $p))))`;
	const mod = binaryen.parseText(text);
	mod.setFeatures(binaryen.Features.MVP | binaryen.Features.ExtendedConst);
	const bytes = mod.emitBinary();
	mod.dispose();
	await expect(translateModule(bytes, { tableBase: TABLE, passiveData: true })).rejects.toThrow(
		'passiveData'
	);
});

function readText(bytes: Uint8Array): string {
	const mod = binaryen.readBinary(bytes);
	mod.setFeatures(binaryen.Features.MVP | binaryen.Features.BulkMemory);
	const text = mod.emitText();
	mod.dispose();
	return text;
}

// a passive segment longer than a page, so an init crosses page runs
const SEGMENT = 70000;
const segmentByte = (i: number) => (i * 13 + 5) & 255;

function bulkGuest(): Uint8Array {
	const hex = Array.from(
		{ length: SEGMENT },
		(_, i) => `\\${segmentByte(i).toString(16).padStart(2, '0')}`
	).join('');
	const wat = `(module
		(import "env" "memory" (memory ${MEMORY_PAGES} ${MEMORY_PAGES}))
		(global $sp (mut i32) (i32.const 0))
		(data $seg "${hex}")
		(data (i32.const 2048) "act")
		(func (export "pattern") (param $a i32) (param $n i32) (local $i i32)
			(loop $top
				(if (i32.lt_u (local.get $i) (local.get $n))
					(then
						(i32.store8 (i32.add (local.get $a) (local.get $i))
							(i32.add (i32.mul (local.get $i) (i32.const 7)) (i32.const 3)))
						(local.set $i (i32.add (local.get $i) (i32.const 1)))
						(br $top)))))
		(func (export "copy") (param i32 i32 i32)
			(memory.copy (local.get 0) (local.get 1) (local.get 2)))
		(func (export "fill") (param i32 i32 i32)
			(memory.fill (local.get 0) (local.get 1) (local.get 2)))
		(func (export "init") (param i32 i32 i32)
			(memory.init $seg (local.get 0) (local.get 1) (local.get 2)))
		(func (export "initActive") (param i32 i32 i32)
			(memory.init 1 (local.get 0) (local.get 1) (local.get 2)))
		(func (export "drop") (data.drop $seg)))`;
	const mod = binaryen.parseText(wat);
	mod.setFeatures(binaryen.Features.MVP | binaryen.Features.BulkMemory);
	const bytes = mod.emitBinary();
	mod.dispose();
	return bytes;
}

const END = HEAP + SPAN;
type Call = [string, number[]];
// overlap in both directions, page crossing, zero length at the end, and every kind of range that must trap
const SCRIPT: Call[] = [
	['pattern', [HEAP, SPAN]],
	['fill', [HEAP + PAGE - 10, 0xab, 2 * PAGE + 20]],
	['copy', [HEAP + 100, HEAP, 3 * PAGE]],
	['copy', [HEAP + 5, HEAP + 3 * PAGE + 77, 2 * PAGE]],
	['copy', [HEAP + PAGE - 3, HEAP + 4 * PAGE - 5, 9]],
	['copy', [HEAP + 7, HEAP + 7, 5000]],
	['init', [HEAP + PAGE - 100, 50, 69000]],
	['init', [HEAP + 5 * PAGE, 0, 1000]],
	['fill', [END, 1, 0]],
	['copy', [END, END, 0]],
	['init', [END, SEGMENT, 0]],
	['fill', [END + 1, 1, 0]],
	['fill', [END - 10, 0x11, 11]],
	['copy', [END - 10, HEAP, 11]],
	['copy', [HEAP, END - 10, 11]],
	['copy', [0xfffffff0 | 0, 0, 0x20]],
	['init', [HEAP, SEGMENT - 5, 6]],
	['init', [HEAP, SEGMENT + 1, 0]],
	['init', [END - 3, 0, 4]],
	['init', [HEAP, 0xffffffff | 0, 2]],
	['initActive', [HEAP, 0, 1]],
	['fill', [HEAP + 2 * PAGE, 0x5c, PAGE]],
	['drop', []],
	['init', [HEAP, 0, 1]],
	['init', [HEAP, 0, 0]],
	['init', [HEAP, 1, 0]]
];

function play(exports: Record<string, unknown>, image: () => Uint8Array) {
	const outcomes: string[] = [];
	const unchanged: boolean[] = [];
	for (const [name, args] of SCRIPT) {
		const before = image();
		let outcome = 'ok';
		try {
			(exports[name] as (...a: number[]) => void)(...args);
		} catch (error) {
			outcome =
				error instanceof WebAssembly.RuntimeError || error instanceof TranslationMiss
					? 'trap'
					: String(error);
		}
		outcomes.push(outcome);
		if (outcome === 'trap') unchanged.push(Buffer.compare(before, image()) === 0);
	}
	return { outcomes, unchanged, final: image() };
}

test('bulk memory over a pager equals an untranslated run, with every range checked before a byte moves', async () => {
	const bytes = bulkGuest();
	const mem = memory();
	const nativeExports = instantiate(bytes, mem) as unknown as Record<string, unknown>;
	const native = play(nativeExports, () => stateAndHeap(mem));
	expect(native.outcomes.filter((o) => o === 'trap').length).toBeGreaterThan(8);
	expect(native.outcomes).toContain('ok');

	for (const arm of [
		{ shape: 'call' as const, dirty: false },
		{ shape: 'inline' as const, dirty: true }
	]) {
		const translated = await translateModule(bytes, {
			tableBase: GUEST_TABLE,
			shape: arm.shape,
			dirty: arm.dirty,
			writeTableBase: arm.dirty ? GUEST_WRITE_TABLE : undefined
		});
		expect(translated.imports).toEqual([
			'folio.slow',
			...(arm.dirty ? ['folio.slow_w'] : []),
			'folio.stack_miss',
			'folio.copy',
			'folio.fill',
			'folio.range'
		]);
		expect(WebAssembly.validate(translated.bytes as BufferSource)).toBe(true);
		const pmem = memory();
		const pager = new Pager({
			memory: pmem,
			layout: layout(3, arm.dirty),
			frames: 3,
			store: mapStore(),
			logicalBytes: END
		});
		const exports = instantiate(translated.bytes, pmem, pager.imports) as unknown as Record<
			string,
			unknown
		>;
		const run = play(exports, () => pagedStateAndHeap(pager));
		expect(run.outcomes).toEqual(native.outcomes);
		expect(run.unchanged).toEqual(native.unchanged);
		expect(run.unchanged.every(Boolean)).toBe(true);
		expect(run.final).toEqual(native.final);
		expect(pager.counts.evictions).toBeGreaterThan(0);
		expect(pager.counts.writebacks).toBeGreaterThan(0);
	}
});

test('bulk memory on the identity host equals an untranslated run', async () => {
	const bytes = bulkGuest();
	const mem = memory();
	const native = play(instantiate(bytes, mem) as unknown as Record<string, unknown>, () =>
		stateAndHeap(mem)
	);
	const translated = await translateModule(bytes, {
		tableBase: GUEST_TABLE,
		shape: 'hybrid',
		hot: new Set(),
		idtop: 0
	});
	const hmem = memory();
	initTable(hmem, GUEST_TABLE, MEMORY_PAGES);
	const exports = instantiate(translated.bytes, hmem, translationHost(hmem, GUEST_TABLE).imports);
	const run = play(exports as unknown as Record<string, unknown>, () => stateAndHeap(hmem));
	expect(run.outcomes).toEqual(native.outcomes);
	expect(run.final).toEqual(native.final);
});

test('bulk memory refuses a gap between the identity region and the heap before moving a byte', async () => {
	const bytes = bulkGuest();
	const { bytes: wasm } = await translateModule(bytes, { tableBase: GUEST_TABLE });
	const mem = memory();
	// identity pages end at 4, the heap starts at 16: a range over pages 3 to 17 spans the gap
	const pager = new Pager({
		memory: mem,
		layout: { ...layout(3), identity: [[0, 4]] },
		frames: 3,
		store: mapStore(),
		logicalBytes: END
	});
	const exports = instantiate(wasm, mem, pager.imports) as unknown as Record<
		string,
		(...a: number[]) => void
	>;
	new Uint8Array(mem.buffer, 3 * PAGE, 8).fill(7);
	expect(() => exports.fill!(3 * PAGE, 9, 14 * PAGE)).toThrow(TranslationMiss);
	expect(new Uint8Array(mem.buffer, 3 * PAGE, 8)).toEqual(new Uint8Array(8).fill(7));
	expect(() => exports.copy!(HEAP, 3 * PAGE, 14 * PAGE)).toThrow('bulk range');
	exports.fill!(HEAP, 1, 10);
});

function accessGuest(): Uint8Array {
	const wat = `(module
		(import "env" "memory" (memory ${MEMORY_PAGES} ${MEMORY_PAGES}))
		(global $sp (mut i32) (i32.const 0))
		(func (export "atom") (param $a i32) (result i64)
			(i32.atomic.store (local.get $a) (i32.const 40))
			(drop (i32.atomic.rmw.add (local.get $a) (i32.add (i32.atomic.load (local.get $a)) (i32.const 2))))
			(drop (i32.atomic.rmw.cmpxchg (local.get $a) (i32.const 82) (i32.const 1000)))
			(i64.atomic.store offset=8 (local.get $a) (i64.const 7))
			(drop (i64.atomic.rmw.xor offset=8 (local.get $a) (i64.const 255)))
			(i64.add (i64.extend_i32_u (i32.atomic.load (local.get $a))) (i64.atomic.load offset=8 (local.get $a))))
		(func (export "notify") (param $a i32) (result i32)
			(memory.atomic.notify offset=4 (local.get $a) (i32.const 1)))
		(func (export "vec") (param $a i32) (param $b i32) (result i32)
			(v128.store (local.get $b) (v128.load (local.get $a)))
			(v128.store offset=16 (local.get $b) (v128.load32_splat (local.get $a)))
			(v128.store offset=32 (local.get $b) (v128.load64_zero offset=3 (local.get $a)))
			(v128.store offset=48 (local.get $b) (v128.load8_lane 3 (local.get $a) (v128.load offset=16 (local.get $b))))
			(v128.store8_lane offset=64 5 (local.get $b) (v128.load (local.get $a)))
			(i32.add
				(i32x4.extract_lane 2 (v128.load (local.get $b)))
				(i32x4.extract_lane 1 (v128.load offset=48 (local.get $b))))))`;
	const mod = binaryen.parseText(wat);
	mod.setFeatures(binaryen.Features.MVP | binaryen.Features.Atomics | binaryen.Features.SIMD128);
	const bytes = mod.emitBinary();
	mod.dispose();
	return bytes;
}

test('atomic and 16-byte accesses, split across pages, equal an untranslated run', async () => {
	const bytes = accessGuest();
	const seed = (mem: WebAssembly.Memory) =>
		new Uint8Array(mem.buffer, HEAP, SPAN).forEach(
			(_, i, all) => (all[i] = (i * 31 + 7) & 255)
		);
	const calls: [string, number[]][] = [
		['atom', [HEAP + PAGE - 8]],
		['atom', [HEAP + 3 * PAGE + 16]],
		['notify', [HEAP + 2 * PAGE]],
		['vec', [HEAP + PAGE - 5, HEAP + 3 * PAGE - 20]],
		['vec', [HEAP + 4 * PAGE - 16, HEAP + 2 * PAGE - 3]]
	];
	const mem = memory();
	seed(mem);
	const native = instantiate(bytes, mem) as unknown as Record<
		string,
		(...a: number[]) => unknown
	>;
	const expected = calls.map(([name, args]) => native[name]!(...args));

	for (const arm of [
		{ shape: 'call' as const, dirty: false },
		{ shape: 'inline' as const, dirty: true }
	]) {
		const translated = await translateModule(bytes, {
			tableBase: GUEST_TABLE,
			shape: arm.shape,
			dirty: arm.dirty,
			writeTableBase: arm.dirty ? GUEST_WRITE_TABLE : undefined
		});
		expect(WebAssembly.validate(translated.bytes as BufferSource)).toBe(true);
		const pmem = memory();
		const pager = new Pager({
			memory: pmem,
			layout: layout(3, arm.dirty),
			frames: 3,
			store: mapStore(),
			logicalBytes: END
		});
		// the seed bytes the native run started from
		const fresh = memory();
		seed(fresh);
		new LogicalHeap(pager).write(HEAP, new Uint8Array(fresh.buffer, HEAP, SPAN).slice());
		const exports = instantiate(translated.bytes, pmem, pager.imports) as unknown as Record<
			string,
			(...a: number[]) => unknown
		>;
		const got = calls.map(([name, args]) => exports[name]!(...args));
		expect(got).toEqual(expected);
		expect(pagedStateAndHeap(pager)).toEqual(stateAndHeap(mem));
		expect(pager.counts.evictions).toBeGreaterThan(0);
		expect(pager.counts.straddles).toBeGreaterThan(0);
	}
});

test('bulk memory is refused with a trace, and a segment of an active data kind starts dropped', async () => {
	const bytes = bulkGuest();
	const err = await translateModule(bytes, { tableBase: TABLE, trace: true }).catch(
		(e: unknown) => e
	);
	expect(err).toBeInstanceOf(TranslateRefusal);
	expect((err as TranslateRefusal).reasons).toEqual([
		'memory.copy',
		'memory.fill',
		'memory.init'
	]);

	// with passiveData the active segment is applied once by folio_init_data, then reads as dropped
	const { bytes: wasm } = await translateModule(bytes, {
		tableBase: GUEST_TABLE,
		passiveData: true
	});
	const mem = memory();
	const exports = instantiate(
		wasm,
		mem,
		translationHost(mem, GUEST_TABLE).imports
	) as unknown as Record<string, (...a: number[]) => void>;
	initTable(mem, GUEST_TABLE, MEMORY_PAGES);
	exports.folio_init_data!();
	expect(new Uint8Array(mem.buffer, 2048, 3)).toEqual(new TextEncoder().encode('act'));
	expect(() => exports.initActive!(HEAP, 0, 1)).toThrow(WebAssembly.RuntimeError);
	exports.init!(HEAP, 0, 4);
	expect(new Uint8Array(mem.buffer, HEAP, 4)).toEqual(Uint8Array.from([5, 18, 31, 44]));
});

test('a module with no globals translates, and the exempt window asks for a stack pointer', async () => {
	const bare = `(module (import "env" "memory" (memory 8 8))
		(func (export "load") (param $p i32) (result i32) (i32.load (local.get $p))))`;
	const mod = binaryen.parseText(bare);
	const bytes = mod.emitBinary();
	mod.dispose();
	const result = await translateModule(bytes, { tableBase: TABLE });
	expect(WebAssembly.validate(result.bytes as BufferSource)).toBe(true);
	await expect(translateModule(bytes, { tableBase: TABLE, exempt: true })).rejects.toThrow(
		'no stack pointer global'
	);
});

test('the host imports follow the mode', async () => {
	const plain = await translateModule(copy, { tableBase: TABLE });
	expect(plain.imports).toEqual(['folio.slow', 'folio.stack_miss']);
	expect(WebAssembly.validate(plain.bytes as BufferSource)).toBe(true);

	const traced = await translateModule(copy, { tableBase: TABLE, trace: true });
	expect(traced.imports).toEqual(['folio.touch', 'folio.stack_miss']);
	expect(WebAssembly.validate(traced.bytes as BufferSource)).toBe(true);

	const dirty = await translateModule(copy, {
		tableBase: TABLE,
		dirty: true,
		writeTableBase: WRITE_TABLE
	});
	expect(dirty.imports).toEqual(['folio.slow', 'folio.slow_w', 'folio.stack_miss']);
});

test('the default shape is call, and the layout hints name the tables', async () => {
	const dflt = await translateModule(copy, { tableBase: TABLE });
	const call = await translateModule(copy, { tableBase: TABLE, shape: 'call' });
	const inline = await translateModule(copy, { tableBase: TABLE, shape: 'inline' });
	expect(dflt.bytes).toEqual(call.bytes);
	expect(inline.bytes).not.toEqual(call.bytes);
	expect(dflt.layoutHints).toEqual({ pageShift: 16, tableBase: TABLE });

	const dirty = await translateModule(copy, {
		tableBase: TABLE,
		dirty: true,
		writeTableBase: WRITE_TABLE
	});
	expect(dirty.layoutHints).toEqual({
		pageShift: 16,
		tableBase: TABLE,
		writeTableBase: WRITE_TABLE
	});
});
