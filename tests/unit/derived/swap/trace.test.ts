import binaryen from 'binaryen';
import { expect, test } from 'vitest';
import {
	faultCurve,
	Pager,
	replayTrace,
	TouchRecorder,
	translateModule,
	workingSet,
	type Layout,
	type PageStore,
	type TouchTrace
} from '../../../../src/derived/swap/index.ts';

const PAGE = 65536;
const HEAP = 4 * PAGE;
const SPAN = 24 * PAGE;
const MEMORY_PAGES = 48;
const WRITE_TABLE = 32 * PAGE;

// the table takes pages 0 to 3, the heap is logical pages 4 to 27, frames start at physical page 4;
// the write table, when asked for, sits in identity pages 32 to 35
function layout(frames: number, dirty = false): Layout {
	return {
		tableBase: 0,
		...(dirty ? { writeTableBase: WRITE_TABLE } : {}),
		identity: dirty
			? [
					[0, 4],
					[32, 36]
				]
			: [[0, 4]],
		heapStart: 4,
		frameRuns: [[4, 4 + frames]]
	};
}

const OFFSETS = {
	sequential: '(i32.mul (local.get $i) (i32.const 4096))',
	strided: '(i32.mul (local.get $i) (i32.const 327680))',
	crossing: '(i32.add (i32.mul (local.get $i) (i32.const 65536)) (i32.const 65533))'
};

// a guest that walks one pattern for n steps and writes the byte it read on every fourth step
function guest(
	pattern: keyof typeof OFFSETS | 'random',
	opts: { load?: string; rewrite?: boolean } = {}
) {
	const load = opts.load ?? 'i32.load8_u';
	const value = opts.rewrite ? '(local.get $v)' : '(i32.add (local.get $v) (i32.const 1))';
	const next =
		pattern === 'random'
			? `(local.set $x (i32.xor (local.get $x) (i32.shl (local.get $x) (i32.const 13))))
				(local.set $x (i32.xor (local.get $x) (i32.shr_u (local.get $x) (i32.const 17))))
				(local.set $x (i32.xor (local.get $x) (i32.shl (local.get $x) (i32.const 5))))
				(local.set $a (i32.add (i32.const ${HEAP}) (i32.rem_u (local.get $x) (i32.const ${SPAN}))))`
			: `(local.set $a (i32.add (i32.const ${HEAP}) (i32.rem_u ${OFFSETS[pattern]} (i32.const ${SPAN}))))`;
	const wat = `(module
		(import "env" "memory" (memory ${MEMORY_PAGES} ${MEMORY_PAGES}))
		(global $sp (mut i32) (i32.const 262144))
		(func (export "run") (param $n i32) (local $i i32) (local $a i32) (local $v i32) (local $x i32)
			(local.set $x (i32.const 2463534242))
			(block $done
				(loop $top
					(br_if $done (i32.ge_u (local.get $i) (local.get $n)))
					${next}
					(local.set $v (${load} (local.get $a)))
					(if (i32.eq (i32.and (local.get $i) (i32.const 3)) (i32.const 0))
						(then (i32.store8 (local.get $a) ${value})))
					(local.set $i (i32.add (local.get $i) (i32.const 1)))
					(br $top))))
	)`;
	const mod = binaryen.parseText(wat);
	mod.setFeatures(binaryen.Features.MVP);
	const bytes = mod.emitBinary();
	mod.dispose();
	return bytes;
}

// the translated guest on a real pager and a real store; the pager's own stats are the reference
async function realRun(bytes: Uint8Array, frames: number, steps: number, dirty = false) {
	const { bytes: wasm } = await translateModule(
		bytes,
		dirty ? { tableBase: 0, dirty: true, writeTableBase: WRITE_TABLE } : { tableBase: 0 }
	);
	const memory = new WebAssembly.Memory({ initial: MEMORY_PAGES, maximum: MEMORY_PAGES });
	const pages = new Map<number, Uint8Array>();
	const store: PageStore = {
		get storedBytes() {
			return pages.size * PAGE;
		},
		read(page, into) {
			const held = pages.get(page);
			if (held) into.set(held);
			else into.fill(0);
		},
		write(page, data) {
			pages.set(page, data.slice());
		}
	};
	const pager = new Pager({
		memory,
		layout: layout(frames, dirty),
		frames,
		store,
		logicalBytes: SPAN + HEAP
	});
	const instance = new WebAssembly.Instance(new WebAssembly.Module(wasm as BufferSource), {
		env: { memory },
		...pager.imports
	});
	(instance.exports.run as (n: number) => void)(steps);
	return pager.counts;
}

// the same guest translated with trace, run on plain memory
async function tracedRun(bytes: Uint8Array, steps: number): Promise<TouchTrace> {
	const recorder = new TouchRecorder();
	const { bytes: wasm } = await translateModule(bytes, { tableBase: 0, trace: true });
	const instance = new WebAssembly.Instance(new WebAssembly.Module(wasm as BufferSource), {
		env: { memory: new WebAssembly.Memory({ initial: MEMORY_PAGES, maximum: MEMORY_PAGES }) },
		...recorder.imports
	});
	(instance.exports.run as (n: number) => void)(steps);
	return recorder.finish();
}

function touchFn(rec: TouchRecorder) {
	return rec.imports.folio!.touch as (a: number, w: number, write: number) => number;
}

test('the recorder keeps every touch in order and grows past its first chunk', () => {
	const rec = new TouchRecorder();
	const touch = touchFn(rec);
	for (let i = 0; i < 70000; i++) expect(touch(i * 4, 4, i & 1)).toBe(0);
	const trace = rec.finish();
	expect(trace.count).toBe(70000);
	expect(trace.addresses[69999]).toBe(69999 * 4);
	expect(trace.flags[69999]).toBe(1 | (4 << 1));
	expect(trace.flags[0]).toBe(4 << 1);
});

test('a crossing touch counts both of its pages as distinct', () => {
	const rec = new TouchRecorder();
	const touch = touchFn(rec);
	touch(PAGE - 2, 4, 0);
	touch(PAGE * 5, 1, 0);
	expect(rec.finish().distinct).toBe(3);
});

test('workingSet counts distinct pages per window with nearest rank', () => {
	const rec = new TouchRecorder();
	const touch = touchFn(rec);
	for (const page of [0, 1, 0, 2, 3, 3, 1]) touch(page * PAGE, 1, 0);
	const trace = rec.finish();
	// windows of 3 hold {0,1} {0,1,2} {0,2,3} {2,3} {3,1}, so the counts are 2 3 3 2 2
	expect(workingSet(trace, 3)).toEqual({ p50: 2, p90: 3, max: 3, distinct: 4 });
	expect(workingSet(trace, 1)).toEqual({ p50: 1, p90: 1, max: 1, distinct: 4 });
	// a trace shorter than the window is one window
	expect(workingSet(trace, 10)).toEqual({ p50: 4, p90: 4, max: 4, distinct: 4 });

	// the first full window is the only one with 3 distinct pages; dropping it moves p90 from 3 to 2
	const again = new TouchRecorder();
	const touchAgain = touchFn(again);
	for (const page of [0, 1, 2, 2, 2, 2]) touchAgain(page * PAGE, 1, 0);
	// windows are 3 2 1 1
	expect(workingSet(again.finish(), 3)).toEqual({ p50: 1, p90: 3, max: 3, distinct: 3 });
});

test('replayTrace refuses a trace whose page size differs from the layout', () => {
	const trace = new TouchRecorder({ pageShift: 12 }).finish();
	expect(() => replayTrace(trace, { frames: 4, layout: layout(4) })).toThrow('trace pages');
});

const cells = [
	['sequential', 4],
	['sequential', 8],
	['sequential', 16],
	['strided', 4],
	['strided', 8],
	['strided', 16],
	['random', 4],
	['random', 8],
	['random', 16]
] as const;

for (const [pattern, frames] of cells) {
	test(`replay equals the real pager: ${pattern}, ${frames} frames`, async () => {
		const steps = 2000;
		const bytes = guest(pattern);
		const real = await realRun(bytes, frames, steps);
		const trace = await tracedRun(bytes, steps);
		const replay = replayTrace(trace, { frames, layout: layout(frames) });
		for (const key of ['hard', 'soft', 'evictions', 'writebacks'] as const)
			expect(replay[key], key).toBe(real[key]);
		expect(real.evictions).toBeGreaterThan(0);
	});
}

test('a crossing read replays exactly', async () => {
	const bytes = guest('crossing', { load: 'i32.load' });
	const real = await realRun(bytes, 4, 600);
	const trace = await tracedRun(bytes, 600);
	const replay = replayTrace(trace, { frames: 4, layout: layout(4) });
	expect(real.straddles).toBeGreaterThan(0);
	expect(replay.straddles).toBe(real.straddles);
	for (const key of ['hard', 'soft', 'evictions', 'writebacks'] as const)
		expect(replay[key], key).toBe(real[key]);
});

test('a guest that rewrites identical bytes replays more writebacks than it makes', async () => {
	const bytes = guest('sequential', { rewrite: true });
	const real = await realRun(bytes, 4, 2000);
	const trace = await tracedRun(bytes, 2000);
	const replay = replayTrace(trace, { frames: 4, layout: layout(4) });
	expect(real.writebacks).toBe(0);
	expect(replay.writebacks).toBeGreaterThan(real.writebacks);
	expect(replay.evictions).toBe(real.evictions);
});

for (const [pattern, rewrite] of [
	['random', false],
	['strided', false],
	['sequential', true]
] as const) {
	test(`replay over a write table equals the real pager: ${pattern}${rewrite ? ', identical rewrites' : ''}`, async () => {
		const bytes = guest(pattern, { rewrite });
		const real = await realRun(bytes, 4, 2000, true);
		const trace = await tracedRun(bytes, 2000);
		const replay = replayTrace(trace, { frames: 4, layout: layout(4, true) });
		for (const key of ['hard', 'soft', 'evictions', 'writebacks'] as const)
			expect(replay[key], key).toBe(real[key]);
		expect(real.writebacks).toBeGreaterThan(0);
		expect(real.dirtyMarks).toBeGreaterThan(0);
	});
}

test('faultCurve gives one row per frame count, thrash as evictions per distinct page', async () => {
	const trace = await tracedRun(guest('random'), 1500);
	const rows = faultCurve(trace, [4, 16], { layout: layout(16) });
	expect(rows.map((r) => r.frames)).toEqual([4, 16]);
	for (const row of rows) expect(row.thrash).toBeCloseTo(row.evictions / trace.distinct);
});
