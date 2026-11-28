import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { Capture } from '/a/lib/js/capture.ts';
import { tiled } from '/a/lib/js/gen.ts';

const here = new URL('.', import.meta.url).pathname;
const pkg = '/d/hashwasm-digest';
const cap = await Capture.fromArgs({
	adapter: 'hashwasm-digest',
	family: 'hash-wasm',
	domain: 'crypto',
	provenance: 'npm',
	modulePath: `${pkg}/modules/sha256.wasm`,
	notes: 'sha256 module extracted from the base64 embedded in hash-wasm 4.13.0 dist/index.umd.js'
});
const P = JSON.parse(readFileSync(here + 'params.json', 'utf8'))[cap.meta.size];
const { createSHA256 } = createRequire(import.meta.url)(`${pkg}/pkg/dist/index.umd.js`);

const h = await createSHA256();
cap.boundary('init');
const data = tiled(P.bytes);
cap.boundary('load');

const out = {};
h.init();
for (let o = 0; o < data.length; o += 1 << 20) h.update(data.subarray(o, o + (1 << 20)));
out.stream = h.digest('hex');
cap.boundary('stream', { ops: P.bytes >> 20 });

let d = new Uint8Array(32);
for (let i = 0; i < P.chain; i++) {
	h.init();
	h.update(d);
	h.update(new Uint8Array([i & 255, (i >> 8) & 255, (i >> 16) & 255]));
	d = h.digest('binary');
}
out.chain = Buffer.from(d).toString('hex');
cap.boundary('chain', { ops: P.chain });

// hmac built on the same hasher instance so the target module does the work
const k = new Uint8Array(64);
k.set(data.subarray(0, 32));
const ipad = k.map((v) => v ^ 0x36);
const opad = k.map((v) => v ^ 0x5c);
h.init();
h.update(ipad);
for (let o = 0; o < data.length; o += 65537) h.update(data.subarray(o, o + 65537));
const inner = h.digest('binary');
h.init();
h.update(opad);
h.update(inner);
out.hmac = h.digest('hex');
cap.boundary('done', { ops: P.chain, last: true });

const correctness = cap.compare(
	JSON.stringify(out),
	here,
	'stream sha256, hash chain and hmac-sha256 equal python3 hashlib/hmac',
	'json'
);
cap.finish({ correctness, metrics: { input_bytes: P.bytes, ops: P.chain } });
