import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { DatabaseSync } from 'node:sqlite';
import { PackedPageStore } from './derived-packed-store.ts';
import { DerivedPageStore } from './derived-pager-store.ts';
import { SqlBlockSpill, TieredPageStore, type SqlLike } from './derived-tiered-store.ts';
import {
	LogicalHeap,
	Pager,
	RawPoolStore,
	physicalPagesFor,
	type Layout,
	type PageStore
} from './elastic-pager.ts';

const PAGE = 65536;
const MIB = 1048576;
const worker = process.env.DRUPFLARE_WORKER ?? '/Users/gamer/gmitch215/drupflare/worker';
const interp = join(worker, '.interp');

const VIEW_NAMES: Record<string, string> = {
	Int8Array: 'HEAP8',
	Uint8Array: 'HEAPU8',
	Int16Array: 'HEAP16',
	Uint16Array: 'HEAPU16',
	Int32Array: 'HEAP32',
	Uint32Array: 'HEAPU32',
	Float32Array: 'HEAPF32',
	Float64Array: 'HEAPF64'
};

function sqlite(): SqlLike {
	const db = new DatabaseSync(':memory:');
	return {
		exec(query, ...bindings) {
			const statement = db.prepare(query);
			const rows = /^\s*select/i.test(query)
				? (statement.all(...(bindings as never[])) as Record<string, unknown>[])
				: (statement.run(...(bindings as never[])), []);
			return { toArray: () => rows };
		}
	};
}

export interface Arm {
	name: string;
	frames: number;
	store: (pageBytes: number) => PageStore;
}

export interface Result {
	arm: string;
	frames: number;
	output: string;
	ms: number;
	logicalMiB: number;
	physicalMiB: number;
	storeMiB: number;
	peakStoreMiB: number;
	/** JS heap in use after the run and a collection, when node runs with --expose-gc */
	jsHeapMiB?: number;
	hard: number;
	writebacks: number;
	extra: Record<string, number>;
}

// the php program: strings of 64 KiB, a third incompressible, the rest repeated blocks
export const program = (n: number) => `<?php
ini_set('memory_limit', '2G');
$a = [];
for ($i = 0; $i < ${n}; $i++) {
	if ($i % 3 === 0) {
		mt_srand($i);
		$blk = '';
		for ($k = 0; $k < 16384; $k++) $blk .= pack('N', mt_rand());
		$s = $blk;
	} else {
		$s = str_repeat('row ' . $i . ' of the heap; ', 3200);
		$s = substr($s, 0, 65536);
	}
	$a[$i] = $s;
}
$c = 0;
foreach ($a as $i => $s) $c = crc32($s . $c . $i);
echo 'sum=', $c, ' n=', count($a), ' bytes=', array_sum(array_map('strlen', $a)), "\\n";
`;

// the shipped interpreter with no translation and no pager, the untranslated baseline for tau
async function runNative(
	code: string,
	_elastic: unknown,
	PhpBase: new (...a: any[]) => any,
	name: string
): Promise<Result> {
	(globalThis as Record<string, unknown>).self ??= {
		location: { href: 'https://invalid.local/php' }
	};
	const { default: factory } = await import(join(interp, 'php8.5-worker.tuned.mjs'));
	const module = new WebAssembly.Module(readFileSync(join(interp, 'php8.5.tuned.wasm')));
	const memory = new WebAssembly.Memory({ initial: 1024, maximum: 65536 });
	const out: string[] = [];
	const php = new PhpBase(Promise.resolve({ default: factory }), {
		ini: 'memory_limit=2G\ndisplay_errors=1',
		instantiateWasm(
			imports: WebAssembly.Imports,
			receive: (instance: WebAssembly.Instance, module: WebAssembly.Module) => void
		) {
			(imports.env as Record<string, unknown>).memory = memory;
			WebAssembly.instantiate(module, imports).then((i) => receive(i, module));
			return {};
		}
	});
	php.addEventListener('output', (e: { detail?: unknown }) => {
		out.push(...([] as string[]).concat((e.detail as string[]) ?? []));
	});
	await php.binary;
	const t0 = performance.now();
	await php.run(code);
	const ms = performance.now() - t0;
	const mib = +(memory.buffer.byteLength / MIB).toFixed(1);
	return {
		arm: name,
		frames: 0,
		output: out.join('').trim(),
		ms: Math.round(ms),
		logicalMiB: mib,
		physicalMiB: mib,
		storeMiB: 0,
		peakStoreMiB: 0,
		hard: 0,
		writebacks: 0,
		extra: {}
	};
}

function heapMiB(): number | undefined {
	const gc = (globalThis as { gc?: () => void }).gc;
	if (!gc) return undefined;
	gc();
	return +(process.memoryUsage().heapUsed / MIB).toFixed(1);
}

export async function runArm(arm: Arm, code: string, capMiB = 1024): Promise<Result> {
	const shape = process.env.PAGER_ARM ?? 'dirty';
	const dir = process.env.PAGER_DIR ?? interp;
	const { default: factory } = await import(join(dir, 'php8.5-worker.elastic.mjs'));
	const PhpBase = (await import(join(worker, 'node_modules/php-wasm/PhpBase.mjs'))).PhpBase;
	if (arm.frames === 0) return runNative(code, factory, PhpBase, arm.name);
	const module = new WebAssembly.Module(readFileSync(join(dir, `php8.5.elastic-${shape}.wasm`)));
	const file = JSON.parse(readFileSync(join(dir, `php8.5.elastic-${shape}.json`), 'utf8'));
	const layout: Layout = {
		...file,
		frameRuns: file.frameRuns.map(([lo, hi]: [number, number | null]) => [lo, hi ?? Infinity])
	};
	// an arm names frames of 64 KiB; a smaller translation page holds proportionally more
	const pageBytes = 1 << (layout.pageShift ?? 16);
	const frames = arm.frames * (PAGE / pageBytes);
	const physical = physicalPagesFor(layout, frames);
	const memory = new WebAssembly.Memory({ initial: physical, maximum: physical });
	const store = arm.store(pageBytes);
	const pager = new Pager({
		memory,
		layout,
		frames,
		store,
		logicalBytes: layout.heapStart * pageBytes
	});
	const heap = new LogicalHeap(pager);
	const out: string[] = [];
	const php = new PhpBase(Promise.resolve({ default: factory }), {
		ini: 'memory_limit=2G\ndisplay_errors=1',
		printErr: (t: string) => out.push(`err: ${t}`),
		__folioHeap: heap,
		__folioHeapHook: (view: { constructor: { name: string } }) =>
			heap.views[VIEW_NAMES[view.constructor.name]! as keyof LogicalHeap['views']],
		instantiateWasm(
			imports: WebAssembly.Imports,
			receive: (instance: WebAssembly.Instance, module: WebAssembly.Module) => void
		) {
			const env = imports.env as Record<string, unknown>;
			env.memory = memory;
			env.emscripten_resize_heap = (requested: number) => {
				if (requested > capMiB * MIB) return 0;
				pager.logicalBytes = Math.max(
					pager.logicalBytes,
					Math.ceil(requested / PAGE) * PAGE
				);
				return 1;
			};
			Object.assign((imports.folio ??= {}), pager.imports.folio);
			WebAssembly.instantiate(module, imports).then(
				(instance) => receive(instance, module),
				(e) => out.push(`instantiate failed: ${e?.message ?? e}`)
			);
			return {};
		}
	});
	php.addEventListener('output', (e: { detail?: unknown }) => {
		out.push(...([] as string[]).concat((e.detail as string[]) ?? []));
	});
	php.addEventListener('error', (e: { detail?: unknown }) => {
		out.push(...([] as string[]).concat((e.detail as string[]) ?? []));
	});
	await php.binary;
	const t0 = performance.now();
	await php.run(code);
	const ms = performance.now() - t0;
	const extra: Record<string, number> = {};
	for (const key of ['spillWrites', 'spillReads', 'poolHits']) {
		const v = (store as unknown as Record<string, unknown>)[key];
		if (typeof v === 'number') extra[key] = v;
	}
	return {
		arm: arm.name,
		frames: arm.frames,
		output: out.join('').trim(),
		ms: Math.round(ms),
		logicalMiB: +(pager.logicalBytes / MIB).toFixed(1),
		physicalMiB: +(memory.buffer.byteLength / MIB).toFixed(1),
		storeMiB: +(store.storedBytes / MIB).toFixed(2),
		peakStoreMiB: +(((store as { peakBytes?: number }).peakBytes ?? 0) / MIB).toFixed(2),
		jsHeapMiB: heapMiB(),
		hard: pager.stats.hard,
		writebacks: pager.stats.writebacks,
		extra
	};
}

export const arms = (poolMiB: number): Record<string, () => Arm> => ({
	native: () => ({ name: 'native, untranslated', frames: 0, store: () => new RawPoolStore() }),
	control: () => ({ name: 'all frames, raw', frames: 4800, store: () => new RawPoolStore() }),
	raw: () => ({ name: '256 frames, raw store', frames: 256, store: () => new RawPoolStore() }),
	derived: () => ({
		name: '256 frames, derived pool',
		frames: 256,
		store: (size) => (size === 4096 ? new PackedPageStore() : new DerivedPageStore())
	}),
	tiered: () => ({
		name: `256 frames, derived ${poolMiB} MiB pool + sqlite`,
		frames: 256,
		store: () => new TieredPageStore(new SqlBlockSpill(sqlite()), { poolBytes: poolMiB * MIB })
	})
});

// matrix: node derived-pager-php.ts matrix OUT.jsonl [repeats]; each cell runs in its own process
async function matrix(out: string, repeats: number) {
	const { execFileSync } = await import('node:child_process');
	const { appendFileSync, writeFileSync } = await import('node:fs');
	const self = new URL(import.meta.url).pathname;
	writeFileSync(out, '');
	const cells: [string, number, number][] = [
		['control', 1500, 8],
		['raw', 1500, 8],
		['derived', 1500, 8],
		['tiered', 1500, 2],
		['tiered', 1500, 8],
		['derived', 3000, 8],
		['tiered', 3000, 4]
	];
	for (const shape of ['dirty', 'call'])
		for (const [which, n, pool] of cells)
			for (let rep = 0; rep < repeats; rep++) {
				const env: Record<string, string | undefined> = {
					...process.env,
					PAGER_ARM: shape
				};
				if (shape === 'call') env.PAGER_DIR ??= '/private/tmp/folio-pager-call';
				const line = execFileSync(
					process.execPath,
					[self, which, String(n), String(pool)],
					{ env, encoding: 'utf8', maxBuffer: 1 << 24 }
				).trim();
				const row = { kind: 'run', shape, which, n, pool, rep, ...JSON.parse(line) };
				appendFileSync(out, JSON.stringify(row) + '\n');
			}
	for (const shape of ['dirty', 'call']) {
		const file = join(
			shape === 'call' ? '/private/tmp/folio-pager-call' : interp,
			`php8.5.elastic-${shape}.wasm`
		);
		appendFileSync(
			out,
			JSON.stringify({ kind: 'module', shape, bytes: readFileSync(file).length }) + '\n'
		);
	}
	appendFileSync(
		out,
		JSON.stringify({
			kind: 'module',
			shape: 'shipped',
			bytes: readFileSync(join(interp, 'php8.5.tuned.wasm')).length
		}) + '\n'
	);
}

if (import.meta.main && process.argv[2] === 'matrix') {
	await matrix(process.argv[3]!, Number(process.argv[4] ?? 3));
} else if (import.meta.main) {
	const which = process.argv[2] ?? 'control';
	const n = Number(process.argv[3] ?? 200);
	const pool = Number(process.argv[4] ?? 8);
	const arm = arms(pool)[which];
	if (!arm) throw new Error(`arms: ${Object.keys(arms(pool)).join(', ')}`);
	console.log(JSON.stringify(await runArm(arm(), program(n))));
}
