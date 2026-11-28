import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { Capture } from '/a/lib/js/capture.ts';
import { tiled } from '/a/lib/js/gen.ts';

const here = new URL('.', import.meta.url).pathname;
const pkg = '/d/hashwasm-digest';
const cap = await Capture.fromArgs({
	adapter: 'hashwasm-kdf',
	family: 'hash-wasm',
	domain: 'crypto',
	provenance: 'npm',
	modulePath: `${pkg}/modules/scrypt.wasm`,
	which: 'last',
	notes: 'scrypt module extracted from the base64 embedded in hash-wasm 4.13.0; each call instantiates it, so boundaries read the latest instance'
});
const P = JSON.parse(readFileSync(here + 'params.json', 'utf8'))[cap.meta.size];
const { scrypt } = createRequire(import.meta.url)(`${pkg}/pkg/dist/index.umd.js`);
const args = (i) => ({
	password: tiled(32, 1 + i),
	salt: tiled(16, 100 + i),
	costFactor: 1 << P.log2n,
	blockSize: 8,
	parallelism: 1,
	hashLength: 32,
	outputType: 'hex'
});

const out = [];
out.push(await scrypt(args(0)));
cap.boundary('init', { ops: 1 });
for (let i = 1; i < P.count - 1; i++) out.push(await scrypt(args(i)));
cap.boundary('load', { ops: P.count - 1 });
out.push(await scrypt(args(P.count - 1)));
cap.boundary('done', { ops: P.count, last: true });

const correctness = cap.compare(
	out.join('\n'),
	here,
	'scrypt digests equal python3 hashlib.scrypt',
	'txt'
);
cap.finish({ correctness, metrics: { input_bytes: P.count * 48, ops: P.count } });
