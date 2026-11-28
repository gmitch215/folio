// folio sharing workload: a seeded stream of read, write and atomic-add calls over one shared word region
import { readFileSync } from 'node:fs';
import { Capture, sha256 } from '/a/lib/js/capture.ts';

const here = new URL('.', import.meta.url).pathname;
const SIZES = { s: 300000, m: 3000000 };
const K = 65536;
const A = 1 << 20; // above the module stack and data at the bottom of memory
const size = process.argv.includes('--size')
	? process.argv[process.argv.indexOf('--size') + 1]
	: 's';
const N = SIZES[size];
const cap = await Capture.fromArgs({
	adapter: 'folio-sharing',
	family: 'Folio',
	domain: 'regions',
	provenance: 'production',
	modulePath: '/d/folio-sharing/module.wasm',
	shipModule: true,
	notes: 'tests/c/sharing.c; a seeded op stream (write, read, atomic add) over 65536 words; the transcript of read and add results is hashed'
});
const memory = new WebAssembly.Memory({ initial: 2, maximum: 8192, shared: true });
const { instance } = await WebAssembly.instantiate(readFileSync(cap.meta.modulePath), {
	env: { memory }
});
const ex = instance.exports;
const need = A + 4 * K;
const have = memory.buffer.byteLength / 65536;
const pages = Math.ceil(need / 65536);
if (pages > have) memory.grow(pages - have);
cap.boundary('init');

let s = 0x2545f491;
const next = () => {
	s = (Math.imul(s, 1664525) + 1013904223) >>> 0;
	return s;
};
const transcript = Buffer.alloc(4 * N);
const quarter = N >> 2;
for (let i = 0; i < N; i++) {
	const kind = next() % 4;
	const addr = A + 4 * (next() % K);
	const val = next();
	let r = 0;
	if (kind === 0) ex.write(addr, val);
	else if (kind === 2) r = ex.add(addr, val) >>> 0;
	else r = ex.read(addr) >>> 0;
	if (kind !== 0) transcript.writeUInt32LE(r, 4 * i);
	if (i + 1 === quarter || i + 1 === 2 * quarter || i + 1 === 3 * quarter)
		cap.boundary('q' + (i + 1) / quarter, { ops: i + 1 });
}
cap.boundary('done', { ops: N });

const region = new Uint8Array(memory.buffer, A, 4 * K);
const text = `sharing ops ${N} transcript ${sha256(transcript)} region ${sha256(region)}\n`;
const correctness = cap.compare(
	text,
	here,
	'transcript and final region sha256 equal a python3 port of tests/c/sharing.c over the same op stream',
	'txt'
);
cap.finish({ correctness, metrics: { input_bytes: 0, ops: N } });
