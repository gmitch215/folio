import { createHash } from 'node:crypto';
import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { Capture } from '/a/lib/js/capture.ts';
import { corpus } from '/a/lib/js/gen.ts';

const here = new URL('.', import.meta.url).pathname;
const pkg = '/d/brotli-wasm-roundtrip/pkg';
const cap = await Capture.fromArgs({
	adapter: 'brotli-wasm-roundtrip',
	family: 'brotli',
	domain: 'compression',
	provenance: 'npm',
	modulePath: `${pkg}/pkg.node/brotli_wasm_bg.wasm`,
	shipModule: true,
	notes: 'brotli-wasm 3.0.1 node build (Rust brotli compiled with wasm-bindgen)'
});
const P = JSON.parse(readFileSync(here + 'params.json', 'utf8'))[cap.meta.size];
const brotli = await createRequire(import.meta.url)(pkg).default;
cap.boundary('init');
const data = corpus(P.bytes);
cap.boundary('load');

const out = [];
let ops = 0;
for (const q of P.levels) {
	const z = brotli.compress(data, { quality: q });
	const back = brotli.decompress(z);
	out.push(`q${q} ${createHash('sha256').update(back).digest('hex')} ${z.length < data.length}`);
	ops++;
	if (ops === 1) cap.boundary('compress', { ops });
}
cap.boundary('done', { ops, last: true });

const correctness = cap.compare(
	out.join('\n'),
	here,
	'decompressed digest after each compression level equals python3 sha256 of the input'
);
cap.finish({ correctness, metrics: { input_bytes: P.bytes, ops } });
