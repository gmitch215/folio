// peak resident memory of saveCheckpoint and loadCheckpoint above a post-gc baseline
// node --expose-gc scripts/research/checkpoint-peak.ts [--pages 1161] [--trials 3] [--dir build/research/checkpoint-peak]
// every measured run is a fresh process and the peak is the kernel's high-water mark (maxRSS), so
// memory V8 kept from an earlier run cannot hide a peak and no sampler can miss one
import { spawnSync } from 'node:child_process';
import { mkdirSync, rmSync } from 'node:fs';
import { DatabaseSync } from 'node:sqlite';
import { sqlDerivedCheckpointStore } from '../../src/derived/checkpoint.ts';
import { createPageCodec } from '../../src/derived/codec.ts';
import {
	loadCheckpoint,
	saveCheckpoint,
	sqlCheckpointStore,
	type CheckpointStore,
	type SqlStorage
} from '../../src/memory/continuation.ts';

const PAGE = 65536;

function rng(seed: number): () => number {
	let s = seed >>> 0;
	return () => {
		s = (Math.imul(s, 1664525) + 1013904223) >>> 0;
		return s;
	};
}

// a quarter zero pages, a half pages of small structured words, a quarter random bytes
function fill(memory: WebAssembly.Memory): void {
	const next = rng(7);
	const words = new Uint32Array(memory.buffer);
	const per = PAGE / 4;
	for (let p = 0; p < words.length / per; p++) {
		if (p % 4 === 0) continue;
		const at = p * per;
		if (p % 4 === 3) for (let i = 0; i < per; i++) words[at + i] = next();
		else for (let i = 0; i < per; i += 2) words[at + i] = (next() % 9000) << 2;
	}
}

// statements are kept by query text, as a Durable Object's sql.exec does, so a bound blob is
// released at the next run and not held until the collector finalizes a throwaway statement
function sqlOver(db: DatabaseSync, gcEach: boolean): SqlStorage {
	const statements = new Map<string, ReturnType<DatabaseSync['prepare']>>();
	return {
		exec(query: string, ...bindings: (string | number | null | ArrayBuffer)[]) {
			const args = bindings.map((v) => (v instanceof ArrayBuffer ? new Uint8Array(v) : v));
			let statement = statements.get(query);
			if (!statement) statements.set(query, (statement = db.prepare(query)));
			if (/^\s*SELECT/i.test(query))
				return { toArray: () => statement.all(...args) as Record<string, unknown>[] };
			statement.run(...args);
			if (gcEach) globalThis.gc!();
			return { toArray: () => [] };
		}
	} as unknown as SqlStorage;
}

// the derived codec is made and used once before the baseline, as a module-scope codec is
function openStore(kind: string, file: string, gcEach: boolean): CheckpointStore {
	const db = new DatabaseSync(file);
	db.exec('PRAGMA journal_mode = OFF; PRAGMA synchronous = OFF');
	const sql = sqlOver(db, gcEach);
	if (kind !== 'derived') return sqlCheckpointStore(sql);
	const codec = createPageCodec();
	const page = new Uint8Array(65536).map((_, i) => (i * 2654435761) >>> 24);
	codec.encodeBlock(page, 6);
	codec.encode(page.subarray(0, 4096));
	return sqlDerivedCheckpointStore(sql, { codec });
}

const maxRssKiB = () => process.resourceUsage().maxRSS;

async function child(args: string[]): Promise<void> {
	const [op, kind, mode, file, pagesArg] = args as [string, string, string, string, string];
	const pages = Number(pagesArg);
	const memory = new WebAssembly.Memory({ initial: pages, maximum: pages + 64 });
	// bounded-gc collects after each write or batch, to separate garbage awaiting the collector from live buffers
	const store = openStore(kind, file, op === 'save' && mode === 'bounded-gc');
	const bounded = mode === 'bounded' || (op === 'save' && mode === 'bounded-gc');
	if (op === 'save') fill(memory);
	else new Uint8Array(memory.buffer).fill(0xaa);
	for (let i = 0; i < 3; i++) globalThis.gc!();
	await new Promise((r) => setTimeout(r, 200));
	const baseline = maxRssKiB();
	const started = performance.now();
	if (op === 'save') {
		// the legacy arm hides the flag, so saveCheckpoint copies each page as it did before
		const target: CheckpointStore = bounded
			? store
			: Object.create(store, { copiesPages: { value: false } });
		saveCheckpoint(target, memory);
	} else {
		const reading: CheckpointStore =
			mode === 'bounded-gc'
				? {
						...store,
						readPages(epoch, indexes, visit) {
							store.readPages!(epoch, indexes, visit);
							globalThis.gc!();
						}
					}
				: store;
		loadCheckpoint(reading, memory, bounded || mode === 'bounded-gc' ? { batchPages: 16 } : {});
	}
	const wallMs = performance.now() - started;
	const peak = maxRssKiB();
	console.log(
		JSON.stringify({
			op,
			kind,
			mode,
			baselineKiB: baseline,
			peakAboveKiB: Math.max(0, peak - baseline),
			wallMs
		})
	);
}

function median(values: number[]): number {
	const sorted = [...values].sort((a, b) => a - b);
	return sorted[Math.floor(sorted.length / 2)]!;
}

function main(): void {
	const flag = (name: string, fallback: string) => {
		const at = process.argv.indexOf(name);
		return at < 0 ? fallback : process.argv[at + 1]!;
	};
	const pages = flag('--pages', '1161');
	const trials = Number(flag('--trials', '3'));
	const dir = flag('--dir', 'build/research/checkpoint-peak');
	mkdirSync(dir, { recursive: true });
	const run = (...args: string[]) => {
		const out = spawnSync(
			process.execPath,
			['--expose-gc', new URL(import.meta.url).pathname, 'child', ...args],
			{ encoding: 'utf8', stdio: ['ignore', 'pipe', 'inherit'], maxBuffer: 1 << 24 }
		);
		if (out.status !== 0) throw new Error(`child ${args.join(' ')} failed`);
		return JSON.parse(out.stdout.trim().split('\n').pop()!) as {
			peakAboveKiB: number;
			baselineKiB: number;
			wallMs: number;
		};
	};
	const rows: string[] = [
		'op | store | mode | peak above baseline MiB (each trial) | median | wall ms (median)'
	];
	for (const kind of ['plain', 'derived']) {
		const loadFile = `${dir}/${kind}-load.db`;
		rmSync(loadFile, { force: true });
		run('save', kind, 'bounded', loadFile, pages);
		for (const op of ['save', 'load'])
			for (const mode of ['legacy', 'bounded', 'bounded-gc']) {
				const peaks: number[] = [];
				const walls: number[] = [];
				for (let t = 0; t < trials; t++) {
					const file = op === 'save' ? `${dir}/${kind}-save-${mode}-${t}.db` : loadFile;
					if (op === 'save') rmSync(file, { force: true });
					const r = run(op, kind, mode, file, pages);
					if (op === 'save') rmSync(file, { force: true });
					peaks.push(r.peakAboveKiB / 1024);
					walls.push(r.wallMs);
				}
				rows.push(
					`${op} | ${kind} | ${mode} | ${peaks.map((p) => p.toFixed(1)).join(', ')} | ${median(peaks).toFixed(1)} | ${median(walls).toFixed(0)}`
				);
				console.log(rows[rows.length - 1]);
			}
		rmSync(loadFile, { force: true });
	}
	console.log(`\n${rows.join('\n')}`);
}

if (process.argv[2] === 'child') await child(process.argv.slice(3));
else main();
