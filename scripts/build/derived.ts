import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { existsSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { delimiter } from 'node:path';

const root = new URL('../../', import.meta.url);
const engine = new URL('experiments/derived-engine/', root);
const zstd = new URL('vendor/zstd/lib/', engine);
const out = new URL('build/derived/', root);
const generated = new URL('src/derived/', root);
const sourceJson = new URL('experiments/derived-engine/wasm/source.json', root);

// bit per enum dm_pred: zero, const, module, temporal, w32, w64, zstd1
const mask = (1 << 0) | (1 << 1) | (1 << 2) | (1 << 3) | (1 << 11) | (1 << 12) | (1 << 13);
const exports = [
	'derived_io',
	'derived_init',
	'derived_decode',
	'derived_block_io',
	'derived_block_decode',
	'derived_persist_used',
	'derived_scratch_peak',
	'derived_stack_paint',
	'derived_stack_peak'
];
const encoderExports = [
	'derived_encode',
	'derived_cost',
	'derived_block_encode',
	'derived_dm_skipped',
	'derived_dm_scratch'
];

const decompress = [
	'decompress/zstd_decompress.c',
	'decompress/zstd_decompress_block.c',
	'decompress/huf_decompress.c',
	'decompress/zstd_ddict.c',
	'common/zstd_common.c',
	'common/error_private.c',
	'common/entropy_common.c',
	'common/fse_decompress.c',
	'common/xxhash.c'
];
const compress = [
	'compress/fse_compress.c',
	'compress/hist.c',
	'compress/huf_compress.c',
	'compress/zstd_compress.c',
	'compress/zstd_compress_literals.c',
	'compress/zstd_compress_sequences.c',
	'compress/zstd_compress_superblock.c',
	'compress/zstd_double_fast.c',
	'compress/zstd_fast.c',
	'compress/zstd_lazy.c',
	'compress/zstd_ldm.c',
	'compress/zstd_opt.c'
];
const excluded = ['BTOPT', 'BTULTRA'].map((n) => `-DZSTD_EXCLUDE_${n}_BLOCK_COMPRESSOR`);

const sha = (bytes: Uint8Array) => createHash('sha256').update(bytes).digest('hex');
const path = (u: URL) => u.pathname;

function clang(): string {
	const dir = process.env.LLVM;
	if (dir) return `${dir.replace(/\/$/, '')}/bin/clang`;
	const brew = '/opt/homebrew/opt/llvm/bin/clang';
	return existsSync(brew) ? brew : 'clang';
}

function cleanPath(): string {
	return (process.env.PATH ?? '')
		.split(delimiter)
		.filter((p) => !p.includes('node_modules/.bin'))
		.join(delimiter);
}

function ensureZstd(): void {
	if (existsSync(new URL('decompress/zstd_decompress.c', zstd))) return;
	const run = spawnSync('bash', [path(new URL('vendor/fetch.sh', engine))], {
		stdio: 'inherit'
	});
	if (run.status !== 0) throw new Error('vendor/fetch.sh failed');
}

function build(name: string, decodeOnly: boolean): Uint8Array {
	const sources = [...decompress, ...(decodeOnly ? [] : compress)].map((f) =>
		path(new URL(f, zstd))
	);
	const exported = decodeOnly ? exports : [...exports, ...encoderExports];
	const persist = decodeOnly ? 131072 : 1572864;
	const args = [
		'--target=wasm32',
		'-O2',
		'-g0',
		'-ffreestanding',
		'-fno-builtin',
		'-nostdlib',
		'-mbulk-memory',
		...(decodeOnly ? ['-DDERIVED_DECODE_ONLY'] : excluded),
		`-DDERIVED_MASK=${mask}`,
		`-DDERIVED_PERSIST=${persist}`,
		'-DNDEBUG',
		'-DZSTD_DISABLE_ASM=1',
		'-DZSTD_LEGACY_SUPPORT=0',
		'-DZSTD_NO_TRACE',
		'-DDYNAMIC_BMI2=0',
		`-I${path(new URL('wasm/shim/', engine))}`,
		`-I${path(new URL('wasm/', engine))}`,
		`-I${path(new URL('src/core/', engine))}`,
		`-I${path(zstd)}`,
		`-I${path(new URL('common/', zstd))}`,
		`-I${path(new URL('decompress/', zstd))}`,
		`-I${path(new URL('compress/', zstd))}`,
		'-Wno-everything',
		path(new URL('wasm/derived_codec.c', engine)),
		path(new URL('src/core/codec2.c', engine)),
		...sources,
		'-o',
		path(new URL(`${name}.wasm`, out)),
		'-Wl,--no-entry,--gc-sections,--strip-all,--stack-first,-z,stack-size=65536',
		...exported.map((e) => `-Wl,--export=${e}`)
	];
	const run = spawnSync(clang(), args, {
		env: { ...process.env, PATH: cleanPath() },
		stdio: 'inherit'
	});
	if (run.status !== 0) throw new Error(`clang failed for ${name}`);
	return readFileSync(new URL(`${name}.wasm`, out));
}

function compilerName(): string {
	const run = spawnSync(clang(), ['--version'], { encoding: 'utf8' });
	return run.stdout.split('\n')[0] ?? 'unknown';
}

function base64(bytes: Uint8Array): string {
	return Buffer.from(bytes).toString('base64');
}

function wrap(text: string, width: number): string {
	const lines: string[] = [];
	for (let i = 0; i < text.length; i += width) lines.push(text.slice(i, i + width));
	return `[\n${lines.map((l) => `\t'${l}'`).join(',\n')}\n].join('')`;
}

export function buildDerived(): { decoder: Uint8Array; codec: Uint8Array } {
	ensureZstd();
	mkdirSync(out, { recursive: true });
	return { decoder: build('decoder', true), codec: build('codec', false) };
}

if (import.meta.main) {
	const { decoder, codec } = buildDerived();
	const write = process.argv.includes('--write');
	const compiler = compilerName();
	const record = JSON.parse(readFileSync(sourceJson, 'utf8')) as {
		sources: Record<string, string>;
		wasmByCompiler: Record<string, { decoder: string; codec: string }>;
	};
	const sources = {
		wrapper: sha(readFileSync(new URL('wasm/derived_codec.c', engine))),
		codec: sha(readFileSync(new URL('src/core/codec.c', engine))),
		codec2: sha(readFileSync(new URL('src/core/codec2.c', engine))),
		codec2Header: sha(readFileSync(new URL('src/core/codec2.h', engine))),
		engineHeader: sha(readFileSync(new URL('src/core/engine.h', engine)))
	};
	const summary = { sources, compiler, decoder: sha(decoder), codec: sha(codec) };
	console.log(
		JSON.stringify({ ...summary, decoderBytes: decoder.length, codecBytes: codec.length })
	);
	if (write) {
		record.sources = sources;
		record.wasmByCompiler[compiler] = { decoder: summary.decoder, codec: summary.codec };
		writeFileSync(sourceJson, `${JSON.stringify(record, null, '\t')}\n`);
		const header =
			'// generated by scripts/build/derived.ts from experiments/derived-engine/wasm; do not edit';
		writeFileSync(
			new URL('decoder-module.ts', generated),
			`${header}\nexport const decoderBase64 =\n${wrap(base64(decoder), 96)};\n`
		);
		writeFileSync(
			new URL('codec-module.ts', generated),
			`${header}\nexport const codecBase64 =\n${wrap(base64(codec), 96)};\n`
		);
	}
}
