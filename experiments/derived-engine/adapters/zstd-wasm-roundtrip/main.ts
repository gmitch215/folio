import { createHash } from 'node:crypto';
import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { Capture } from '/a/lib/js/capture.ts';
import { corpus } from '/a/lib/js/gen.ts';

const here = new URL('.', import.meta.url).pathname;
const pkg = '/d/zstd-wasm-roundtrip/pkg';
const cap = await Capture.fromArgs({
	adapter: 'zstd-wasm-roundtrip',
	family: 'zstd',
	domain: 'compression',
	provenance: 'npm',
	modulePath: `${pkg}/dist/common/zstd.wasm`,
	shipModule: true,
	notes: '@bokuweb/zstd-wasm 0.0.27 common build (zstd compiled with emscripten)'
});
const P = JSON.parse(readFileSync(here + 'params.json', 'utf8'))[cap.meta.size];
const zstd = createRequire(import.meta.url)(pkg);
await zstd.init();
cap.boundary('init');
const data = corpus(P.bytes);
cap.boundary('load');

const out = [];
let ops = 0;
for (const q of P.levels) {
	const z = zstd.compress(data, q);
	const back = zstd.decompress(z);
	out.push(`l${q} ${createHash('sha256').update(back).digest('hex')} ${z.length < data.length}`);
	ops++;
	if (ops === 1) cap.boundary('compress', { ops });
}
cap.boundary('done', { ops, last: true });

const correctness = cap.compare(
	out.join('\n'),
	here,
	'decompressed digest after each zstd level equals python3 sha256 of the input'
);
cap.finish({ correctness, metrics: { input_bytes: P.bytes, ops } });
