// folio records workload: digest_all over n generated records placed in linear memory
import { readFileSync } from 'node:fs';
import { Capture, sha256 } from '/a/lib/js/capture.ts';

const here = new URL('.', import.meta.url).pathname;
const SIZES = { s: 2000, m: 20000 };
const size = process.argv.includes('--size')
	? process.argv[process.argv.indexOf('--size') + 1]
	: 's';
const n = SIZES[size];
const cap = await Capture.fromArgs({
	adapter: 'folio-records',
	family: 'Folio',
	domain: 'records',
	provenance: 'production',
	modulePath: '/d/folio-records/module.wasm',
	shipModule: true,
	notes: 'tests/c/records.c; records of 0 to 4096 bytes from a 32-bit LCG (seed 0x2545F491), digests written 32 bytes each'
});
const memory = new WebAssembly.Memory({ initial: 2, maximum: 8192, shared: true });
const { instance } = await WebAssembly.instantiate(readFileSync(cap.meta.modulePath), {
	env: { memory }
});
const ex = instance.exports;
cap.boundary('init');

// the generator matches golden.ts: lengths for every record first, then the bytes record by record
let s = 0x2545f491;
const next = () => {
	s = (Math.imul(s, 1664525) + 1013904223) >>> 0;
	return s;
};
const lens = Array.from({ length: n }, () => next() % 4097);
const total = lens.reduce((a, b) => a + b, 0);
const T = 1 << 20; // above the module stack and data at the bottom of memory
const O = T + 8 * n;
const D = (O + 32 * n + 15) & ~15;
const need = D + total;
const pages = Math.ceil(need / 65536);
const have = memory.buffer.byteLength / 65536;
if (pages > have) memory.grow(pages - have);

const mem = new Uint8Array(memory.buffer);
const dv = new DataView(memory.buffer);
let off = 0;
for (let r = 0; r < n; r++) {
	dv.setUint32(T + 8 * r, D + off, true);
	dv.setUint32(T + 8 * r + 4, lens[r], true);
	for (let j = 0; j < lens[r]; j++) mem[D + off + j] = next() >>> 24;
	off += lens[r];
}
cap.boundary('load');

const got = ex.digest_all(T, n, O);
cap.boundary('digest', { ops: n });

const out = new Uint8Array(memory.buffer, O, 32 * n);
const text = `records ${got} digests ${sha256(out)}\n`;
const correctness = cap.compare(
	text,
	here,
	'digest of every record equals a python3 port of tests/c/records.c over the same generated records',
	'txt'
);
cap.finish({ correctness, metrics: { input_bytes: total, ops: n } });
