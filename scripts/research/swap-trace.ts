import binaryen from 'binaryen';
import { mkdirSync, writeFileSync } from 'node:fs';
import { arch, cpus, platform, totalmem } from 'node:os';
import { join } from 'node:path';
import {
	faultCurve,
	Pager,
	replayTrace,
	TouchRecorder,
	translateModule,
	workingSet,
	type FaultRow,
	type Layout,
	type PagerStats,
	type PageStore,
	type TouchTrace,
	type WorkingSet
} from '../../src/derived/swap/index.ts';

// the guest generator of tests/unit/derived/swap/trace.test.ts, copied so the study imports no test
const PAGE = 65536;
const HEAP = 4 * PAGE;
const SPAN = 24 * PAGE;
const MEMORY_PAGES = 40;
const STEPS = 2000;
const SLOWDOWN_STEPS = 2000000;
const SLOWDOWN_RUNS = 5;
const CELL_FRAMES = [4, 8, 16];
const CURVE_FRAMES = [2, 4, 8, 16, 24];
const WINDOW = 256;
const RANDOM_SEED = 2463534242;

export const PATTERNS = ['sequential', 'strided', 'random'] as const;
export type Pattern = (typeof PATTERNS)[number];

const STRIDE_BYTES: Record<'sequential' | 'strided', number> = {
	sequential: 4096,
	strided: 5 * PAGE
};

const RANDOM_STEP = `(local.set $x (i32.xor (local.get $x) (i32.shl (local.get $x) (i32.const 13))))
(local.set $x (i32.xor (local.get $x) (i32.shr_u (local.get $x) (i32.const 17))))
(local.set $x (i32.xor (local.get $x) (i32.shl (local.get $x) (i32.const 5))))`;

// one access per turn; every fourth turn writes back the byte it read, or the byte plus one
function guest(pattern: Pattern, rewrite = false): Uint8Array {
	const advance = pattern === 'random' ? RANDOM_STEP : '';
	const index =
		pattern === 'random'
			? '(local.get $x)'
			: `(i32.mul (local.get $i) (i32.const ${STRIDE_BYTES[pattern]}))`;
	const value = rewrite ? '(local.get $v)' : '(i32.add (local.get $v) (i32.const 1))';
	const wat = `(module
	(import "env" "memory" (memory ${MEMORY_PAGES} ${MEMORY_PAGES}))
	(global $sp (mut i32) (i32.const 262144))
	(func (export "run") (param $n i32) (local $i i32) (local $a i32) (local $v i32) (local $x i32)
		(local.set $x (i32.const ${RANDOM_SEED}))
		(block $done
			(loop $top
				(br_if $done (i32.ge_u (local.get $i) (local.get $n)))
				${advance}
				(local.set $a (i32.add (i32.const ${HEAP}) (i32.rem_u ${index} (i32.const ${SPAN}))))
				(local.set $v (i32.load8_u (local.get $a)))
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

// the logical heap is pages 4 to 27; frames start at physical page 4
function layout(frames: number): Layout {
	return { tableBase: 0, identity: [[0, 4]], heapStart: 4, frameRuns: [[4, 4 + frames]] };
}

function runExport(instance: WebAssembly.Instance): (steps: number) => void {
	return instance.exports.run as (steps: number) => void;
}

// the translated guest on a real pager and an in-memory store; the pager's stats are the reference
async function realRun(bytes: Uint8Array, frames: number, steps: number): Promise<PagerStats> {
	const { bytes: wasm } = await translateModule(bytes, { tableBase: 0 });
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
		layout: layout(frames),
		frames,
		store,
		logicalBytes: SPAN + HEAP
	});
	const instance = new WebAssembly.Instance(new WebAssembly.Module(wasm as BufferSource), {
		env: { memory },
		...pager.imports
	});
	runExport(instance)(steps);
	return { ...pager.counts };
}

async function traceOf(bytes: Uint8Array, steps: number): Promise<TouchTrace> {
	const recorder = new TouchRecorder();
	const { bytes: wasm } = await translateModule(bytes, { tableBase: 0, trace: true });
	const instance = new WebAssembly.Instance(new WebAssembly.Module(wasm as BufferSource), {
		env: { memory: new WebAssembly.Memory({ initial: MEMORY_PAGES, maximum: MEMORY_PAGES }) },
		...recorder.imports
	});
	runExport(instance)(steps);
	return recorder.finish();
}

// the *Ms fields are wall-clock time, so only the counters are compared
export function mismatchedKeys(real: PagerStats, replay: PagerStats): string[] {
	return (Object.keys(real) as (keyof PagerStats)[])
		.filter((key) => !key.endsWith('Ms'))
		.filter((key) => real[key] !== replay[key]);
}

export interface CellRow {
	kind: 'cell';
	pattern: Pattern;
	rewrite: boolean;
	frames: number;
	steps: number;
	writeEvery: number;
	real: PagerStats;
	replay: PagerStats;
	mismatched: string[];
}

export async function fidelityCell(
	pattern: Pattern,
	frames: number,
	steps: number,
	rewrite = false
): Promise<CellRow> {
	const bytes = guest(pattern, rewrite);
	const real = await realRun(bytes, frames, steps);
	const trace = await traceOf(bytes, steps);
	const replay = { ...replayTrace(trace, { frames, layout: layout(frames) }) };
	return {
		kind: 'cell',
		pattern,
		rewrite,
		frames,
		steps,
		writeEvery: 4,
		real,
		replay,
		mismatched: mismatchedKeys(real, replay)
	};
}

export interface CurveRow extends FaultRow {
	kind: 'curve';
	pattern: Pattern;
	steps: number;
}

export interface WorkingRow extends WorkingSet {
	kind: 'working-set';
	pattern: Pattern;
	steps: number;
	window: number;
}

export interface TraceRow {
	kind: 'trace';
	pattern: Pattern;
	steps: number;
	touches: number;
	distinct: number;
}

export async function curveRows(
	pattern: Pattern,
	steps: number
): Promise<(TraceRow | CurveRow | WorkingRow)[]> {
	const trace = await traceOf(guest(pattern), steps);
	const curve = faultCurve(trace, CURVE_FRAMES, { layout: layout(Math.max(...CURVE_FRAMES)) });
	return [
		{ kind: 'trace', pattern, steps, touches: trace.count, distinct: trace.distinct },
		...curve.map((row): CurveRow => ({ kind: 'curve', pattern, steps, ...row })),
		{
			kind: 'working-set',
			pattern,
			steps,
			window: WINDOW,
			...workingSet(trace, WINDOW)
		}
	];
}

export interface RunRow {
	kind: 'run';
	arm: 'native' | 'traced';
	round: number;
	steps: number;
	ms: number;
	touches: number | null;
}

// each round runs both arms once, native first; only run(n) is inside the timer
export async function slowdownRuns(steps: number, rounds: number): Promise<RunRow[]> {
	const bytes = guest('random');
	const native = new WebAssembly.Module(bytes as BufferSource);
	const { bytes: wasm } = await translateModule(bytes, { tableBase: 0, trace: true });
	const traced = new WebAssembly.Module(wasm as BufferSource);
	const rows: RunRow[] = [];
	const memory = () => new WebAssembly.Memory({ initial: MEMORY_PAGES, maximum: MEMORY_PAGES });
	for (let round = 1; round <= rounds; round++) {
		const plain = new WebAssembly.Instance(native, { env: { memory: memory() } });
		const start = performance.now();
		runExport(plain)(steps);
		rows.push({
			kind: 'run',
			arm: 'native',
			round,
			steps,
			ms: roundMs(performance.now() - start),
			touches: null
		});

		const recorder = new TouchRecorder();
		const instrumented = new WebAssembly.Instance(traced, {
			env: { memory: memory() },
			...recorder.imports
		});
		const begin = performance.now();
		runExport(instrumented)(steps);
		const ms = performance.now() - begin;
		rows.push({
			kind: 'run',
			arm: 'traced',
			round,
			steps,
			ms: roundMs(ms),
			touches: recorder.finish().count
		});
	}
	return rows;
}

function roundMs(ms: number): number {
	return Math.round(ms * 1000) / 1000;
}

function median(values: number[]): number {
	const sorted = [...values].sort((a, b) => a - b);
	const mid = sorted.length >> 1;
	return sorted.length % 2 ? sorted[mid]! : (sorted[mid - 1]! + sorted[mid]!) / 2;
}

function round2(value: number): number {
	return Math.round(value * 100) / 100;
}

function armStats(rows: RunRow[], arm: RunRow['arm']) {
	const runs = rows.filter((row) => row.arm === arm).map((row) => row.ms);
	return {
		medianMs: round2(median(runs)),
		minMs: round2(Math.min(...runs)),
		maxMs: round2(Math.max(...runs)),
		runsMs: runs.map(roundMs)
	};
}

export interface SummaryInput {
	cells: CellRow[];
	curves: (TraceRow | CurveRow | WorkingRow)[];
	runs: RunRow[];
}

const REPORTED = ['hard', 'soft', 'evictions', 'writebacks'] as const;

// the rewrite cell is an upper bound: the replay stores every page it evicts, so its fills split
// into hard and zero differently, and its clean evictions become writebacks; the fill total holds
const BOUND_KEYS = ['hard', 'zero', 'writebacks', 'cleanEvictions'];

export function summarize(input: SummaryInput) {
	const fidelity = input.cells.map((cell) => {
		const onlyBoundKeys = cell.mismatched.every((key) => BOUND_KEYS.includes(key));
		const fills = cell.replay.hard + cell.replay.zero === cell.real.hard + cell.real.zero;
		const bound =
			cell.rewrite &&
			onlyBoundKeys &&
			fills &&
			cell.replay.writebacks >= cell.real.writebacks &&
			cell.replay.cleanEvictions <= cell.real.cleanEvictions;
		const verdict = cell.mismatched.length === 0 ? 'equal' : bound ? 'upper bound' : 'differ';
		return {
			pattern: cell.pattern,
			frames: cell.frames,
			rewrite: cell.rewrite,
			verdict,
			real: Object.fromEntries(REPORTED.map((key) => [key, cell.real[key]])),
			replay: Object.fromEntries(REPORTED.map((key) => [key, cell.replay[key]]))
		};
	});
	const native = armStats(input.runs, 'native');
	const traced = armStats(input.runs, 'traced');
	const touches = input.runs.find((row) => row.arm === 'traced')?.touches ?? null;
	return {
		fidelity: {
			cells: fidelity.length,
			equal: fidelity.filter((row) => row.verdict === 'equal').length,
			rows: fidelity
		},
		curves: input.curves
			.filter((row): row is CurveRow => row.kind === 'curve')
			.map(({ pattern, frames, hard, soft, evictions, writebacks, thrash }) => ({
				pattern,
				frames,
				hard,
				soft,
				evictions,
				writebacks,
				thrash: round2(thrash)
			})),
		workingSet: input.curves
			.filter((row): row is WorkingRow => row.kind === 'working-set')
			.map(({ pattern, p50, p90, max, distinct }) => ({ pattern, p50, p90, max, distinct })),
		slowdown: {
			steps: input.runs[0]?.steps ?? 0,
			rounds: native.runsMs.length,
			touches,
			native,
			traced,
			ratio: round2(traced.medianMs / native.medianMs)
		}
	};
}

function jsonl(rows: unknown[]): string {
	return rows.map((row) => JSON.stringify(row)).join('\n') + '\n';
}

function environment() {
	const cores = cpus();
	return {
		label: 'local',
		node: process.version,
		platform: platform(),
		arch: arch(),
		cpuModel: cores[0]?.model ?? 'unknown',
		logicalCores: cores.length,
		memoryGiB: round2(totalmem() / 2 ** 30)
	};
}

export async function study(outDir: string) {
	mkdirSync(outDir, { recursive: true });
	const log: string[] = [];
	const say = (line: string) => {
		log.push(line);
		console.log(line);
	};

	const cells: CellRow[] = [];
	const plan: { pattern: Pattern; frames: number; rewrite: boolean }[] = [
		...PATTERNS.flatMap((pattern) =>
			CELL_FRAMES.map((frames) => ({ pattern, frames, rewrite: false }))
		),
		{ pattern: 'sequential', frames: 4, rewrite: true }
	];
	for (const { pattern, frames, rewrite } of plan) {
		const row = await fidelityCell(pattern, frames, STEPS, rewrite);
		cells.push(row);
		say(
			`fidelity ${pattern} frames=${frames} rewrite=${rewrite} ` +
				`mismatched=${row.mismatched.join(',') || 'none'}`
		);
	}

	const curves: (TraceRow | CurveRow | WorkingRow)[] = [];
	for (const pattern of PATTERNS) {
		const rows = await curveRows(pattern, STEPS);
		curves.push(...rows);
		say(`curves ${pattern} rows=${rows.length}`);
	}

	const runs = await slowdownRuns(SLOWDOWN_STEPS, SLOWDOWN_RUNS);
	for (const row of runs) say(`slowdown ${row.arm} round=${row.round} ms=${row.ms}`);

	writeFileSync(join(outDir, 'raw-fidelity.jsonl'), jsonl(cells));
	writeFileSync(join(outDir, 'raw-curves.jsonl'), jsonl(curves));
	writeFileSync(join(outDir, 'raw-slowdown.jsonl'), jsonl(runs));
	writeFileSync(
		join(outDir, 'summary.json'),
		JSON.stringify(summarize({ cells, curves, runs }), null, 2) + '\n'
	);
	writeFileSync(join(outDir, 'environment.json'), JSON.stringify(environment(), null, 2) + '\n');
	writeFileSync(join(outDir, 'run.log'), log.join('\n') + '\n');
	return { cells: cells.length, curves: curves.length, runs: runs.length };
}

if (import.meta.main) {
	const outDir = process.argv[2];
	if (!outDir) throw new Error('usage: swap-trace.ts OUTDIR');
	console.log(JSON.stringify(await study(outDir)));
}
