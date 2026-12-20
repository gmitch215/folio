import binaryen from 'binaryen';
import { spawnSync } from 'node:child_process';
import { appendFileSync, existsSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { arch, cpus, loadavg, platform, tmpdir, totalmem } from 'node:os';
import { join } from 'node:path';
import { DatabaseSync } from 'node:sqlite';
import {
	createSwap,
	sqlSpill,
	swapPoolStore,
	swapTieredStore,
	translateModule,
	type Layout,
	type SwapStore
} from '../../src/derived/swap/index.ts';

const KIB = 1024;
const MIB = 1024 * KIB;
const PAGE = 65536;
const IDENTITY_PAGES = 16;
const LO = IDENTITY_PAGES * PAGE;
const POOL_BYTES = 16 * MIB;
const RMW_COUNT = 16384;
const SEED = 2463534242;
const WRITE_TABLE = 4 * PAGE;
const SAMPLES = 4096;

export interface Cell {
	program: 'synthetic' | 'corpus';
	arm: 'native' | 'resident' | 'swap';
	/** logical heap in MiB; 4096 stops one page short of 4 GiB */
	heapMiB: number;
	frameMiB?: number;
	store?: 'pool' | 'tiered';
	rep?: number;
}

export interface CellResult extends Cell {
	/** one-minute load average when the cell started */
	load1: number;
	setupMs: number;
	wallMs: number;
	phases: Record<string, number>;
	check: Record<string, number>;
	pager?: Record<string, number>;
	store_?: Record<string, number>;
	residency?: Record<string, number>;
	maxRssMiB: number;
}

// the heap ends at `heapMiB`, except 4096, where the top page of the 32-bit space is left out
const endOf = (heapMiB: number) => (heapMiB >= 4096 ? 0xffff0000 : heapMiB * MIB);

function build(wat: string, features: number): Uint8Array {
	const mod = binaryen.parseText(wat);
	mod.setFeatures(features);
	const bytes = mod.emitBinary();
	mod.dispose();
	return bytes;
}

const XORSHIFT32 = `(local.set $x (i32.xor (local.get $x) (i32.shl (local.get $x) (i32.const 13))))
(local.set $x (i32.xor (local.get $x) (i32.shr_u (local.get $x) (i32.const 17))))
(local.set $x (i32.xor (local.get $x) (i32.shl (local.get $x) (i32.const 5))))`;

// bulk fill, a sparse stamp that makes pages differ, a bulk copy, random read-modify-write, a sweep
function syntheticModule(): Uint8Array {
	return build(
		`(module
	(import "env" "memory" (memory 1))
	(global $sp (mut i32) (i32.const 0))
	(func (export "fill") (param $lo i32) (param $n i32)
		(memory.fill (local.get $lo) (i32.const 90) (local.get $n)))
	(func (export "copy") (param $d i32) (param $s i32) (param $n i32)
		(memory.copy (local.get $d) (local.get $s) (local.get $n)))
	(func (export "stamp") (param $lo i32) (param $n i32)
		(local $off i32) (local $end i32) (local $x i64) (local $k i32)
		(local.set $x (i64.const 88172645463325252))
		(local.set $off (local.get $lo))
		(local.set $end (i32.add (local.get $lo) (local.get $n)))
		(loop $top
			(if (i32.lt_u (i32.add (local.get $off) (i32.const 64)) (local.get $end))
				(then
					(local.set $k (i32.const 0))
					(loop $w
						(local.set $x (i64.xor (local.get $x) (i64.shl (local.get $x) (i64.const 13))))
						(local.set $x (i64.xor (local.get $x) (i64.shr_u (local.get $x) (i64.const 7))))
						(local.set $x (i64.xor (local.get $x) (i64.shl (local.get $x) (i64.const 17))))
						(i64.store (i32.add (local.get $off) (i32.shl (local.get $k) (i32.const 3))) (local.get $x))
						(local.set $k (i32.add (local.get $k) (i32.const 1)))
						(br_if $w (i32.lt_u (local.get $k) (i32.const 8))))
					(local.set $off (i32.add (local.get $off) (i32.const 4096)))
					(br $top)))))
	(func (export "rmw") (param $lo i32) (param $n i32) (param $count i32) (result i32)
		(local $x i32) (local $a i32) (local $v i32) (local $acc i32) (local $i i32)
		(local.set $x (i32.const ${SEED}))
		(loop $top
			(if (i32.lt_u (local.get $i) (local.get $count))
				(then
					${XORSHIFT32}
					(local.set $a (i32.add (local.get $lo)
						(i32.and (i32.rem_u (local.get $x) (i32.sub (local.get $n) (i32.const 8))) (i32.const -4))))
					(local.set $v (i32.load (local.get $a)))
					(i32.store (local.get $a) (i32.add (local.get $v) (local.get $x)))
					(local.set $acc (i32.xor (local.get $acc) (local.get $v)))
					(local.set $i (i32.add (local.get $i) (i32.const 1)))
					(br $top))))
		(local.get $acc))
	(func (export "sum") (param $lo i32) (param $n i32) (result i32)
		(local $off i32) (local $end i32) (local $acc i32)
		(local.set $off (local.get $lo))
		(local.set $end (i32.add (local.get $lo) (local.get $n)))
		(loop $top
			(if (i32.lt_u (i32.add (local.get $off) (i32.const 4)) (local.get $end))
				(then
					(local.set $acc (i32.mul (i32.xor (local.get $acc) (i32.load (local.get $off))) (i32.const 16777619)))
					(local.set $off (i32.add (local.get $off) (i32.const 4096)))
					(br $top))))
		(local.get $acc)))`,
		binaryen.Features.MVP | binaryen.Features.BulkMemory
	);
}

const CORPUS_FEATURES =
	binaryen.Features.MVP | binaryen.Features.Atomics | binaryen.Features.BulkMemory;

// the corpus program as built; `max` rewrites only the memory maximum its import declares
function corpusModule(path: string, max?: number): Uint8Array {
	const bytes = readFileSync(path);
	if (max === undefined) return bytes;
	const mod = binaryen.readBinary(bytes);
	mod.setFeatures(CORPUS_FEATURES);
	const text = mod
		.emitText()
		.replace(/(\(import "env" "memory" \(memory \S+ \d+) \d+( shared\))/, `$1 ${max}$2`);
	mod.dispose();
	return build(text, CORPUS_FEATURES);
}

const mixOnce = (value: number) => {
	let x = value >>> 0;
	x = (x ^ (x << 13)) >>> 0;
	x = (x ^ (x >>> 17)) >>> 0;
	return (x ^ (x << 5)) >>> 0;
};

// a page-spill adapter over node:sqlite with the `exec(...).toArray()` shape a Durable Object has
function sqliteSql(path: string) {
	const db = new DatabaseSync(path);
	db.exec('PRAGMA journal_mode = OFF; PRAGMA synchronous = OFF;');
	const prepared = new Map<string, ReturnType<DatabaseSync['prepare']>>();
	const counts = { inserts: 0, selects: 0 };
	return {
		counts,
		sql: {
			exec(query: string, ...bindings: (string | number | ArrayBuffer)[]) {
				let statement = prepared.get(query);
				if (!statement) prepared.set(query, (statement = db.prepare(query)));
				const args = bindings.map((b) =>
					b instanceof ArrayBuffer ? new Uint8Array(b) : b
				);
				if (/^\s*select/i.test(query)) {
					counts.selects++;
					return { toArray: () => statement.all(...args) as Record<string, unknown>[] };
				}
				if (/^\s*insert/i.test(query)) counts.inserts++;
				statement.run(...args);
				return { toArray: () => [] as Record<string, unknown>[] };
			}
		}
	};
}

const cellKey = (c: Cell) =>
	[c.program, c.arm, c.heapMiB, c.frameMiB ?? '', c.store ?? '', c.rep ?? 0].join('/');

async function runCell(cell: Cell, corpusPath: string, spillDir: string): Promise<CellResult> {
	const end = endOf(cell.heapMiB);
	const n = end - LO;
	const synthetic = cell.program === 'synthetic';
	const phases: Record<string, number> = {};
	const timed = <T>(name: string, fn: () => T): T => {
		const t0 = performance.now();
		const out = fn();
		phases[name] = performance.now() - t0;
		return out;
	};
	const load1 = loadavg()[0]!;
	const setupStart = performance.now();
	const widened = cell.arm !== 'swap';
	const original = synthetic ? syntheticModule() : corpusModule(corpusPath);
	const module = synthetic || !widened ? original : corpusModule(corpusPath, 65536);

	let exports: Record<string, (...args: number[]) => number | void>;
	let read32: (address: number) => number;
	let write32: (address: number, value: number) => void;
	let swap: ReturnType<typeof createSwap> | undefined;
	let spill: ReturnType<typeof sqliteSql> | undefined;
	let store: SwapStore | undefined;
	const frames = cell.arm === 'resident' ? Math.ceil(n / PAGE) : (cell.frameMiB ?? 0) * 16;
	const sharedMax = widened ? 65536 : 8192;
	const memoryFor = (pages: number) =>
		synthetic
			? undefined
			: new WebAssembly.Memory({ initial: pages, maximum: sharedMax, shared: true });

	if (cell.arm === 'native') {
		const pages = end / PAGE;
		const memory = synthetic
			? new WebAssembly.Memory({ initial: pages })
			: new WebAssembly.Memory({ initial: pages, maximum: pages, shared: true });
		exports = new WebAssembly.Instance(new WebAssembly.Module(module as BufferSource), {
			env: { memory }
		}).exports as typeof exports;
		read32 = (a) => new DataView(memory.buffer).getUint32(a, true);
		write32 = (a, v) => new DataView(memory.buffer).setUint32(a, v, true);
	} else {
		const translated = await translateModule(module, {
			tableBase: 0,
			dirty: true,
			writeTableBase: WRITE_TABLE
		});
		const layout: Layout = {
			tableBase: 0,
			writeTableBase: WRITE_TABLE,
			identity: [[0, IDENTITY_PAGES]],
			heapStart: IDENTITY_PAGES,
			frameRuns: [[IDENTITY_PAGES, IDENTITY_PAGES + frames]]
		};
		if (cell.store === 'tiered') {
			spill = sqliteSql(join(spillDir, 'spill.sqlite'));
			store = swapTieredStore({ poolBytes: POOL_BYTES, spill: sqlSpill(spill.sql) });
		} else store = swapPoolStore({ mode: 'derived' });
		swap = createSwap({
			layout,
			frames,
			logicalBytes: end,
			store,
			memory: memoryFor(IDENTITY_PAGES + frames),
			pinned: false
		});
		exports = new WebAssembly.Instance(
			new WebAssembly.Module(translated.bytes as BufferSource),
			swap.imports
		).exports as typeof exports;
		const heap = swap.heap;
		read32 = (a) => new DataView(heap.read(a, 4).buffer).getUint32(0, true);
		write32 = (a, v) => {
			const bytes = new Uint8Array(4);
			new DataView(bytes.buffer).setUint32(0, v, true);
			heap.write(a, bytes);
		};
	}
	const setupMs = performance.now() - setupStart;

	const check: Record<string, number> = {};
	if (synthetic) {
		const half = Math.floor(n / 2 / 4096) * 4096;
		timed('fill', () => exports.fill!(LO, n));
		timed('stamp', () => exports.stamp!(LO, n));
		timed('copy', () => exports.copy!(LO + half, LO, half));
		check.rmw = (timed('rmw', () => exports.rmw!(LO, n, RMW_COUNT)) as number) >>> 0;
		check.sum = (timed('sum', () => exports.sum!(LO, n)) as number) >>> 0;
	} else {
		const count = n / 4;
		write32(LO - 4, SEED);
		timed('dependent', () => exports.dependent_program!(LO, count));
		timed('mix', () => exports.program!(LO, count, 1));
		let bad = 0;
		let fold = 0;
		timed('verify', () => {
			for (let k = 0; k < SAMPLES; k++) {
				const i = Math.floor((k * (count - 1)) / (SAMPLES - 1));
				const got = read32(LO + 4 * i);
				if (got !== mixOnce(SEED + i + 1)) bad++;
				fold = (fold ^ got) >>> 0;
			}
		});
		check.bad = bad;
		check.fold = fold;
	}
	const wallMs = Object.entries(phases)
		.filter(([name]) => name !== 'verify')
		.reduce((sum, [, ms]) => sum + ms, 0);

	const result: CellResult = {
		...cell,
		load1,
		setupMs,
		wallMs,
		phases,
		check,
		maxRssMiB: Math.round((process.resourceUsage().maxRSS * KIB) / MIB)
	};
	if (swap) {
		result.pager = { ...swap.pager.stats } as unknown as Record<string, number>;
		const r = swap.residency();
		result.residency = {
			totalMiB: r.total / MIB,
			framesMiB: r.frames / MIB,
			tablesMiB: (r.translationTable + r.writeTable) / MIB,
			storesMiB: r.stores / MIB,
			linearMiB: r.linearMemoryBytes / MIB
		};
		const stats = store as unknown as Record<string, number>;
		result.store_ = {
			storedMiB: store!.storedBytes / MIB,
			residentMiB: store!.residentBytes / MIB,
			peakResidentMiB: (store!.peakResidentBytes ?? 0) / MIB,
			...(spill
				? {
						spillWrites: stats.spillWrites!,
						spillReads: stats.spillReads!,
						poolHits: stats.poolHits!,
						spilledMiB: stats.spilledBytes! / MIB,
						sqlInserts: spill.counts.inserts,
						sqlSelects: spill.counts.selects
					}
				: {})
		};
	}
	return result;
}

function cellsFor(heaps: number[], frames: number[], reps: number): Cell[] {
	const cells: Cell[] = [];
	for (const heapMiB of heaps)
		for (const program of ['synthetic', 'corpus'] as const)
			for (let rep = 0; rep < reps; rep++) {
				cells.push({ program, arm: 'native', heapMiB, rep });
				if (heapMiB <= 2048) cells.push({ program, arm: 'resident', heapMiB, rep });
				for (const frameMiB of frames)
					for (const store of ['pool', 'tiered'] as const)
						cells.push({ program, arm: 'swap', heapMiB, frameMiB, store, rep });
			}
	return cells;
}

const median = (values: number[]) => {
	const sorted = [...values].sort((a, b) => a - b);
	const mid = sorted.length >> 1;
	return sorted.length % 2 ? sorted[mid]! : (sorted[mid - 1]! + sorted[mid]!) / 2;
};

export function summarize(rows: CellResult[]) {
	const groups = new Map<string, CellResult[]>();
	for (const row of rows) {
		const key = cellKey({ ...row, rep: 0 });
		groups.set(key, [...(groups.get(key) ?? []), row]);
	}
	const out = [...groups.values()].map((group) => {
		const first = group[0]!;
		const walls = group.map((r) => r.wallMs);
		const mid = (pick: (r: CellResult) => number | undefined) =>
			median(group.map((r) => pick(r) ?? 0));
		const reference = rows.find(
			(r) => r.program === first.program && r.heapMiB === first.heapMiB && r.arm === 'native'
		);
		return {
			program: first.program,
			arm: first.arm,
			heapMiB: first.heapMiB,
			frameMiB: first.frameMiB,
			store: first.store,
			n: group.length,
			wallMs: { median: median(walls), min: Math.min(...walls), max: Math.max(...walls) },
			faults: {
				hard: mid((r) => r.pager?.hard),
				zero: mid((r) => r.pager?.zero),
				evictions: mid((r) => r.pager?.evictions),
				writebacks: mid((r) => r.pager?.writebacks),
				slow: mid((r) => r.pager?.slow),
				wslow: mid((r) => r.pager?.wslow)
			},
			residentMiB: mid((r) => r.residency?.totalMiB),
			storedMiB: mid((r) => r.store_?.storedMiB),
			storeResidentMiB: mid((r) => r.store_?.residentMiB),
			spillWrites: mid((r) => r.store_?.spillWrites),
			sqlInserts: mid((r) => r.store_?.sqlInserts),
			maxRssMiB: mid((r) => r.maxRssMiB),
			equalToNative: reference
				? group.every((r) => JSON.stringify(r.check) === JSON.stringify(reference.check))
				: undefined
		};
	});
	return out;
}

function environment() {
	return {
		node: process.version,
		v8: process.versions.v8,
		platform: platform(),
		arch: arch(),
		cpu: cpus()[0]?.model,
		cpus: cpus().length,
		memoryGiB: Math.round(totalmem() / (KIB * MIB))
	};
}

const [, script, mode, arg, extra] = process.argv;

if (mode === 'cell') {
	const result = await runCell(
		JSON.parse(arg!) as Cell,
		process.env.FOLIO_CORPUS ?? 'build/fixture.wasm',
		process.env.FOLIO_SPILL_DIR ?? tmpdir()
	);
	console.log(JSON.stringify(result));
} else if (mode === 'sweep') {
	// folio-swap-gigabyte sweep <out dir> [heaps:frames:reps]; a rerun skips cells already in raw-cells.jsonl
	const out = arg!;
	mkdirSync(out, { recursive: true });
	const [heapsText = '1024,2048,4096', framesText = '64,96', repsText = '3'] = (
		extra ?? ''
	).split(':');
	const cells = cellsFor(
		heapsText.split(',').map(Number),
		framesText.split(',').map(Number),
		Number(repsText)
	);
	const raw = join(out, 'raw-cells.jsonl');
	const done = new Set(
		existsSync(raw)
			? readFileSync(raw, 'utf8')
					.trim()
					.split('\n')
					.filter(Boolean)
					.map((line) => cellKey(JSON.parse(line) as Cell))
			: []
	);
	writeFileSync(join(out, 'environment.json'), JSON.stringify(environment(), null, 2) + '\n');
	for (const cell of cells) {
		if (done.has(cellKey(cell))) continue;
		const child = spawnSync(
			process.execPath,
			['--max-old-space-size=2048', script!, 'cell', JSON.stringify(cell)],
			{ encoding: 'utf8', maxBuffer: 64 * MIB, timeout: 60 * 60 * 1000 }
		);
		const line = child.stdout.trim().split('\n').at(-1) ?? '';
		if (child.status !== 0 || !line.startsWith('{')) {
			appendFileSync(
				join(out, 'run.log'),
				`FAILED ${cellKey(cell)} status=${child.status} ${child.stderr.slice(-400)}\n`
			);
			continue;
		}
		appendFileSync(raw, line + '\n');
		const row = JSON.parse(line) as CellResult;
		appendFileSync(
			join(out, 'run.log'),
			`${cellKey(cell)} wall=${Math.round(row.wallMs)}ms rss=${row.maxRssMiB}MiB\n`
		);
	}
	const rows = readFileSync(raw, 'utf8')
		.trim()
		.split('\n')
		.map((line) => JSON.parse(line) as CellResult);
	writeFileSync(join(out, 'summary.json'), JSON.stringify(summarize(rows), null, 2) + '\n');
	writeFileSync(join(out, 'DONE'), 'done\n');
}
