import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { Capture } from '/a/lib/js/capture.ts';
import { tiled } from '/a/lib/js/gen.ts';

const here = new URL('.', import.meta.url).pathname;
const dist = '/d/sodium-crypto/pkg/dist/modules';
const cap = await Capture.fromArgs({
	adapter: 'sodium-crypto',
	family: 'libsodium',
	domain: 'crypto',
	provenance: 'npm',
	modulePath: '/d/sodium-crypto/module.wasm',
	shipModule: true
});
const wl = JSON.parse(readFileSync(here + 'workload.json', 'utf8'));
const { messages, max_kib: maxKib } = wl.sizes[cap.meta.size];

const sodium = createRequire(import.meta.url)(`${dist}/libsodium-wrappers.js`);
await sodium.ready;
cap.boundary('init');

const key = Uint8Array.from({ length: 32 }, (_, i) => i);
const msgs = [];
let input = 0;
for (let i = 0; i < messages; i++) {
	const n = 1024 + ((i * 7919) % (maxKib * 1024));
	msgs.push(tiled(n, 100 + i));
	input += n;
}
cap.boundary('load', { ops: messages });

const hex = (u8) => Array.from(u8, (b) => b.toString(16).padStart(2, '0')).join('');
const blake = msgs.map((m) => sodium.crypto_generichash(32, m));
cap.boundary('blake2b', { ops: messages });
const mac = msgs.map((m) => sodium.crypto_auth(m, key));
cap.boundary('mac', { ops: 2 * messages });
const sha = msgs.map((m) => sodium.crypto_hash(m));
cap.boundary('sha512', { ops: 3 * messages });

const lines = msgs.map((m, i) => `${i} ${m.length} ${hex(blake[i])} ${hex(mac[i])} ${hex(sha[i])}`);
const output = lines.join('\n') + '\n';
cap.boundary('done', { ops: 4 * messages, last: true });

const correctness = cap.compare(
	output,
	here,
	'blake2b-256, hmac-sha512-256 and sha512 of each message equal the golden from python3 hashlib and hmac',
	'txt'
);
cap.finish({ correctness, metrics: { input_bytes: input, ops: 4 * messages } });
