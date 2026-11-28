// generates the source-built tool adapters on paisley-park from the recipe outputs (run there: node mktools.ts [id...]);
// goldens come from the native build of the same source (gcc, same recipe), module.wasm is copied beside the adapter.
// WASI_BUILD is the build root (the one dobuild.sh writes out/ and src/ under); DERIVED_ROOT is the derived root.
import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import {
	chmodSync,
	copyFileSync,
	existsSync,
	mkdirSync,
	mkdtempSync,
	readFileSync,
	readdirSync,
	statSync,
	writeFileSync
} from 'node:fs';

const R = process.env.DERIVED_ROOT;
const WASI_BUILD = process.env.WASI_BUILD;
if (!R || !WASI_BUILD) throw new Error('DERIVED_ROOT and WASI_BUILD must be set');
const A = R + '/adapters';
const DATA = R + '/adapters-data/wasi-src';
const OUT = WASI_BUILD + '/out';
const SIZES = ['s', 'm'] as const;
const PROG = { on: 'read', fractions: [0.25, 0.5, 0.75] };
const MIX = 'mix-{size}.bin';
const SDK_NOTE =
	'Built in the folio-wasi-sdk:34 image (wasi-sdk 34, sources pinned in lib/wasi/recipes)';

interface Tool {
	id: string;
	family: string;
	domain: string;
	bin: string;
	argv: string[];
	stdin?: string;
	stdout?: 'text' | 'file';
	obs?: string;
	progress?: string;
	hook?: string[];
	params?: Record<string, Record<string, number>>;
	mkdirs?: string[];
	notes: string;
}

const TOOLS: Tool[] = [
	{
		id: 'wasi-box2d',
		family: 'Box2D',
		domain: 'physics',
		bin: 'box2d/b2sample',
		argv: ['b2sample', '{rows}', '{steps}'],
		stdout: 'text',
		hook: ['init', 'p25', 'p50', 'p75'],
		params: { s: { rows: 40, steps: 240 }, m: { rows: 70, steps: 360 } },
		notes: 'box2d 3.2.0 (scalar, single worker) stepping a box pyramid on a ground plane, with a small driver that hashes every body transform; the driver calls the folio.boundary import after setup and at each quarter of the steps'
	},
	{
		id: 'wasi-zlib',
		family: 'zlib',
		domain: 'compression',
		bin: 'zlib/minigzip',
		argv: ['minigzip', '-6'],
		stdin: MIX,
		stdout: 'file',
		obs: '/tmp/scratch/stdout.bin',
		progress: MIX,
		notes: 'zlib 1.4 minigzip -6, stdin to stdout, built from the release tarball with wasi-sdk 34'
	},
	{
		id: 'wasi-zstd',
		family: 'zstd',
		domain: 'compression',
		bin: 'zstd/zstd',
		argv: [
			'zstd',
			'-9',
			'-f',
			'-q',
			'--no-progress',
			'-T1',
			'/data/' + MIX,
			'-o',
			'/scratch/out.zst'
		],
		obs: '/tmp/scratch/out.zst',
		progress: MIX,
		notes: 'zstd 1.6.0 CLI level 9, single thread, no asm'
	},
	{
		id: 'wasi-lz4',
		family: 'lz4',
		domain: 'compression',
		bin: 'lz4/lz4',
		argv: ['lz4', '-9', '-f', '-q', '/data/' + MIX, '/scratch/out.lz4'],
		obs: '/tmp/scratch/out.lz4',
		progress: MIX,
		notes: 'lz4 1.11.1 CLI level 9 (lz4hc)'
	},
	{
		id: 'wasi-brotli',
		family: 'brotli',
		domain: 'compression',
		bin: 'brotli/brotli',
		argv: ['brotli', '-q', '9', '-f', '-o', '/scratch/out.br', '/data/' + MIX],
		obs: '/tmp/scratch/out.br',
		progress: MIX,
		notes: 'brotli 1.2.1 CLI quality 9'
	},
	{
		id: 'wasi-bzip2',
		family: 'bzip2',
		domain: 'compression',
		bin: 'bzip2/bzip2',
		argv: ['bzip2', '-9', '-c'],
		stdin: MIX,
		stdout: 'file',
		obs: '/tmp/scratch/stdout.bin',
		progress: MIX,
		notes: 'bzip2 1.0.8 -9 stdin to stdout'
	},
	{
		id: 'wasi-sqlite',
		family: 'SQLite',
		domain: 'databases',
		bin: 'sqlite/sqlite3',
		argv: ['sqlite3'],
		stdin: 'load-{size}.sql',
		stdout: 'text',
		progress: 'load-{size}.sql',
		notes: 'sqlite 3.54.1 amalgamation shell on an in-memory database fed a generated sql script (inserts, indexes, joins, deletes, fts5, integrity check); output is the query results'
	},
	{
		id: 'wasi-expat',
		family: 'expat',
		domain: 'xml-data',
		bin: 'expat/xmlwf',
		argv: ['xmlwf', '-d', '/scratch/xml', '/data/big-{size}.xml'],
		obs: '/tmp/scratch/xml/big-{size}.xml',
		mkdirs: ['/tmp/scratch/xml'],
		progress: 'big-{size}.xml',
		notes: 'expat 2.11.0 xmlwf -d writing canonical XML of a generated catalog with an internal entity'
	},
	{
		id: 'wasi-libpng',
		family: 'libpng',
		domain: 'graphics',
		bin: 'libpng/pngscale',
		argv: ['pngscale', '/data/img-{size}.png', '/scratch/out.png'],
		obs: '/tmp/scratch/out.png',
		progress: 'img-{size}.png',
		notes: 'libpng 1.6.59 simplified API: decode a generated RGB png, 2x2 box downscale, re-encode (zlib 1.4); setjmp through wasm exception handling'
	},
	{
		id: 'wasi-libsodium',
		family: 'libsodium',
		domain: 'crypto',
		bin: 'libsodium/sodium-hash',
		argv: ['sodium-hash', '/data/' + MIX, '{mem}'],
		stdout: 'text',
		progress: MIX,
		params: { s: { mem: 16384 }, m: { mem: 65536 } },
		notes: 'libsodium 1.0.22 with a small driver: sha256, sha512, blake2b, poly1305, chacha20 over the file, then argon2id (16 or 64 MiB) and ed25519 sign/verify'
	},
	{
		id: 'wasi-jq',
		family: 'jq',
		domain: 'dev-tools',
		bin: 'jq/jq',
		argv: ['jq', '-c', '-f', '/data/q.jq', '/data/big-{size}.json'],
		stdout: 'text',
		progress: 'big-{size}.json',
		notes: 'jq 1.8.2 running a group/aggregate filter over a generated json array'
	}
];

const sha256 = (data: Buffer | string) => createHash('sha256').update(data).digest('hex');
const pretty = (x: unknown) => JSON.stringify(x, null, '\t');
const runScript = (id: string) =>
	`#!/bin/sh\nexec node /a/lib/wasi/harness.ts /a/${id}/config.json "$@"\n`;

function sub(s: string, size: string, t: Tool): string {
	let out = s.replaceAll('{size}', size);
	for (const [k, v] of Object.entries(t.params?.[size] ?? {}))
		out = out.replaceAll(`{${k}}`, String(v));
	return out;
}

// the estimate from the sandbox manifest of an earlier run, or the defaults when there is none
function estimate(id: string, size: string): { est_s: number; est_mb: number } {
	const mf = `/tmp/b-${id}-${size}/manifest.json`;
	let w = 10;
	let mb = 200;
	if (existsSync(mf)) {
		const x = JSON.parse(readFileSync(mf, 'utf8')).metrics;
		w = Math.max(5, Math.ceil((x.wall_ms / 1000) * 1.5) + 2);
		mb = Math.ceil((x.host_rss_peak / 1048576) * 1.3) + 50;
	}
	return { est_s: w, est_mb: mb };
}

function nativeRun(t: Tool, size: string): { data: Buffer; tmp: string } {
	const nb = OUT + '/' + t.bin + '.native';
	const tmp = mkdtempSync('/tmp/b-gold-');
	mkdirSync(tmp + '/scratch', { recursive: true });
	for (const d of t.mkdirs ?? [])
		mkdirSync(d.replace('/tmp/scratch', tmp + '/scratch'), { recursive: true });
	const m = (a: string) =>
		a.replaceAll('/data/', DATA + '/').replaceAll('/scratch/', tmp + '/scratch/');
	const argv = t.argv.slice(1).map((a) => m(sub(a, size, t)));
	const input = t.stdin ? readFileSync(DATA + '/' + sub(t.stdin, size, t)) : undefined;
	const r = spawnSync(nb, argv, { input });
	if (r.status !== 0) {
		throw new Error(`native ${t.id} ${size} failed: ${String(r.stderr).slice(-300)}`);
	}
	let data: Buffer;
	if (t.stdout === 'file') {
		data = r.stdout;
	} else if (t.obs) {
		data = readFileSync(sub(t.obs, size, t).replaceAll('/tmp/scratch', tmp + '/scratch'));
	} else {
		data = r.stdout;
	}
	return { data, tmp };
}

function make(t: Tool) {
	const d = A + '/' + t.id;
	mkdirSync(d + '/golden', { recursive: true });
	copyFileSync(OUT + '/' + t.bin + '.wasm', d + '/module.wasm');
	const msha = sha256(readFileSync(d + '/module.wasm'));
	const check = `sha256 of the output (${t.obs ? 'file' : 'stdout'}) equals the golden from the native build of the same source`;
	const cfg: Record<string, unknown> = {
		id: t.id,
		family: t.family,
		domain: t.domain,
		provenance: 'source-built',
		module: '{dir}/module.wasm',
		module_sha256: msha,
		ship_module: true,
		check,
		args: [t.argv[0]],
		preopens: { '/data': '/d/wasi-src', '/scratch': '/tmp/scratch' },
		mkdirs: ['/tmp/scratch', ...(t.mkdirs ?? [])],
		golden: 'golden/{size}.sha256',
		sizes: {} as Record<string, unknown>
	};
	if (t.stdin) cfg.stdin = '/d/wasi-src/' + t.stdin;
	if (t.stdout === 'file') cfg.stdout_to = '/tmp/scratch/stdout.bin';
	else if (t.obs) cfg.observable = t.obs;
	if (cfg.stdin === undefined) delete cfg.stdin;
	const sizes = cfg.sizes as Record<string, unknown>;
	const est: Record<string, { est_s: number; est_mb: number }> = {};
	for (const s of SIZES) {
		const { data } = nativeRun(t, s);
		writeFileSync(`${d}/golden/${s}.sha256`, sha256(data) + '\n');
		if (t.hook) {
			sizes[s] = { args: t.argv.slice(1).map((a) => sub(a, s, t)), input_bytes: null };
		} else {
			const inp = sub(t.progress!, s, t);
			sizes[s] = {
				args: t.argv.slice(1).map((a) => sub(a, s, t)),
				input_bytes: statSync(DATA + '/' + inp).size,
				progress: { ...PROG, files: ['/d/wasi-src/' + inp] }
			};
		}
		est[s] = estimate(t.id, s);
	}
	if (t.hook) cfg.boundary_names = t.hook;
	writeFileSync(d + '/config.json', pretty(cfg));
	writeFileSync(d + '/run', runScript(t.id));
	chmodSync(d + '/run', 0o755);
	const adapter = {
		id: t.id,
		family: t.family,
		domain: t.domain,
		provenance: 'source-built',
		host: 'node',
		module: { sha256: msha, path: 'module.wasm' },
		sizes: est,
		boundaries: t.hook ? [...t.hook, 'done'] : ['init', 'p25', 'p50', 'p75', 'done'],
		check,
		expected_q: 4,
		profile: false,
		notes:
			t.notes +
			`. ${SDK_NOTE} and run under node:wasi; boundaries are fractions of input bytes read plus init at the first read and done at exit. Golden from the native gcc build of the same source.`
	};
	writeFileSync(d + '/adapter.json', pretty(adapter));
	console.log('made', t.id);
}

const SG: Record<string, [string, string, string]> = {
	quicksort: [
		'algorithms',
		'stdout',
		'quicksort of 50000 generated integers (the benchmark loads its knob file before bench.start)'
	],
	bz2: ['compression', 'stdout', 'bzip2 compress and decompress round trip of the default input'],
	'blind-sig': ['crypto', 'stdout', 'RSA blind signature (rust)'],
	'blake3-scalar': ['crypto', 'stderr', 'blake3 scalar hashing of a 3 MB input (rust)'],
	regex: ['text-processing', 'stderr', 'rust regex crate over a text corpus']
};

function makeSg(name: string) {
	const [dom, obsk, desc] = SG[name];
	const src = WASI_BUILD + '/src/sightglass/benchmarks/' + name;
	const i = 'wasi-sg-' + name;
	const d = A + '/' + i;
	const dd = R + '/adapters-data/wasi-sightglass/' + name;
	mkdirSync(d + '/golden', { recursive: true });
	mkdirSync(dd, { recursive: true });
	for (const f of readdirSync(src)) {
		if (
			!['Dockerfile', 'rust-benchmark', 'benchmark.wasm'].includes(f) &&
			statSync(src + '/' + f).isFile()
		) {
			copyFileSync(src + '/' + f, dd + '/' + f);
		}
	}
	copyFileSync(src + '/benchmark.wasm', d + '/module.wasm');
	const msha = sha256(readFileSync(d + '/module.wasm'));
	const exp = readFileSync(`${src}/benchmark.${obsk}.expected`);
	writeFileSync(`${d}/golden/s.sha256`, sha256(exp) + '\n');
	const input = dd + '/default.input';
	const check = `sha256 of ${obsk} equals the sha256 of the benchmark's own expected output file`;
	const cfg: Record<string, unknown> = {
		id: i,
		family: 'Sightglass',
		domain: dom,
		provenance: 'benchmark',
		module: '{dir}/module.wasm',
		module_sha256: msha,
		ship_module: true,
		check,
		args: ['benchmark'],
		preopens: { '.': '/d/wasi-sightglass/' + name },
		mkdirs: ['/tmp/scratch'],
		init_on_open: true,
		golden: 'golden/{size}.sha256',
		sizes: { s: { input_bytes: existsSync(input) ? statSync(input).size : null } }
	};
	if (obsk === 'stderr') {
		cfg.stderr_to = '/tmp/scratch/stderr.bin';
		cfg.observable = '/tmp/scratch/stderr.bin';
	}
	writeFileSync(d + '/config.json', pretty(cfg));
	writeFileSync(d + '/run', runScript(i));
	chmodSync(d + '/run', 0o755);
	const adapter = {
		id: i,
		family: 'Sightglass',
		domain: dom,
		provenance: 'benchmark',
		host: 'node',
		module: { sha256: msha, path: 'module.wasm' },
		sizes: { s: estimate(i, 's') },
		boundaries: ['init', 'start', 'end', 'done'],
		check,
		expected_q: 4,
		profile: false,
		notes:
			`Sightglass benchmark ${name} (bytecodealliance/sightglass f0d2040f, prebuilt benchmark.wasm and its workload files): ${desc}. ` +
			'bench.start and bench.end are host imports and become the start and end boundaries; init is the first path_open. ' +
			'Only size s exists: the suite ships one workload per benchmark with one expected output, and no independent oracle exists for a rescaled one.'
	};
	writeFileSync(d + '/adapter.json', pretty(adapter));
	console.log('made', i);
}

const PB = ['gemm', '3mm', 'cholesky', 'jacobi-2d', 'floyd-warshall', 'correlation'];
const PBDESC: Record<string, string> = {
	gemm: 'dense matrix multiply',
	'3mm': 'three chained matrix products',
	cholesky: 'cholesky factorisation',
	'jacobi-2d': '2d jacobi stencil sweeps',
	'floyd-warshall': 'all pairs shortest paths on integers',
	correlation: 'correlation matrix of a data set'
};

function makePb(k: string) {
	const i = 'wasi-polybench-' + k;
	const d = A + '/' + i;
	mkdirSync(d + '/golden', { recursive: true });
	const check =
		'sha256 of the array dump (stderr) equals the golden from the native gcc build of the same kernel and data set';
	const cfg: Record<string, unknown> = {
		id: i,
		family: 'PolyBench/C',
		domain: 'scientific',
		provenance: 'benchmark',
		ship_module: true,
		check,
		args: [k],
		preopens: { '/scratch': '/tmp/scratch' },
		mkdirs: ['/tmp/scratch'],
		stderr_to: '/tmp/scratch/stderr.bin',
		observable: '/tmp/scratch/stderr.bin',
		golden: 'golden/{size}.sha256',
		boundary_names: ['start', 'init', 'kernel'],
		sizes: {} as Record<string, unknown>
	};
	const sizes = cfg.sizes as Record<string, unknown>;
	const est: Record<string, { est_s: number; est_mb: number }> = {};
	const mods: Record<string, string> = {};
	for (const sz of SIZES) {
		copyFileSync(`${OUT}/polybench/${k}-${sz}.wasm`, `${d}/module-${sz}.wasm`);
		const msha = sha256(readFileSync(`${d}/module-${sz}.wasm`));
		mods[sz] = msha;
		const r = spawnSync(`${OUT}/polybench/${k}-${sz}.native`, [], {});
		if (r.status !== 0) throw new Error(`native ${i} ${sz} failed`);
		writeFileSync(`${d}/golden/${sz}.sha256`, sha256(r.stderr) + '\n');
		sizes[sz] = { module: `{dir}/module-${sz}.wasm`, module_sha256: msha, input_bytes: null };
		est[sz] = estimate(i, sz);
	}
	cfg.module = (sizes.s as Record<string, unknown>).module;
	writeFileSync(d + '/config.json', pretty(cfg));
	writeFileSync(d + '/run', runScript(i));
	chmodSync(d + '/run', 0o755);
	const adapter = {
		id: i,
		family: 'PolyBench/C',
		domain: 'scientific',
		provenance: 'benchmark',
		host: 'node',
		module: { sha256: mods.s, path: 'module-s.wasm' },
		modules: mods,
		sizes: est,
		boundaries: ['start', 'init', 'kernel', 'done'],
		check,
		expected_q: 4,
		profile: false,
		notes:
			`PolyBench/C 4.2.1 (MatthiasJReisinger/PolyBenchC-4.2.1 at 3e872547) kernel ${k} (${PBDESC[k]}), MEDIUM data set for s and LARGE for m, one module per size. ` +
			`Built with wasi-sdk 34; polybench.c is patched to call the folio.boundary import when the timer starts (arrays initialised) and stops (kernel finished). ` +
			'Boundaries: start (constructor), init, kernel, done. Only +,-,*,/ and sqrt are used so wasm and the native gcc build (-ffp-contract=off) agree bit for bit; the array dump is the checked output.'
	};
	writeFileSync(d + '/adapter.json', pretty(adapter));
	console.log('made', i);
}

function main() {
	const want = process.argv.slice(2);
	for (const t of TOOLS) {
		if (
			(want.length === 0 || want.includes(t.id)) &&
			existsSync(OUT + '/' + t.bin + '.wasm') &&
			existsSync(OUT + '/' + t.bin + '.native')
		) {
			make(t);
		}
	}
	for (const n of Object.keys(SG)) {
		if (want.length === 0 || want.includes('wasi-sg-' + n) || want.includes('sg')) makeSg(n);
	}
	for (const k of PB) {
		if (want.length === 0 || want.includes('wasi-polybench-' + k) || want.includes('polybench'))
			makePb(k);
	}
}

main();
