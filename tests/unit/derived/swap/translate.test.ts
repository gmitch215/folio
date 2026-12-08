import binaryen from 'binaryen';
import { expect, test } from 'vitest';
import { Pager, translateModule, TranslateRefusal } from '../../../../src/derived/swap/index.ts';
import {
	guest,
	TABLE as GUEST_TABLE,
	HEAP,
	instantiate,
	lateImports,
	layout,
	mapStore,
	memory,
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

test('a module with bulk memory is refused with its reason', async () => {
	const bulk = assemble(`
		(func (export "fill")
			(memory.fill (i32.const 0) (i32.const 0) (i32.const 4)))`);
	const err = await translateModule(bulk, { tableBase: TABLE }).catch((e: unknown) => e);
	expect(err).toBeInstanceOf(TranslateRefusal);
	expect((err as TranslateRefusal).reasons).toEqual(['memory.fill']);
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
