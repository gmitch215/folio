// folio generalized workload: program() runs a xorshift kernel over count words of linear memory
import { readFileSync } from 'node:fs';
import { Capture, sha256 } from '/a/lib/js/capture.ts';

const here = new URL('.', import.meta.url).pathname;
const SIZES = { s: { count: 20000, rounds: 32 }, m: { count: 200000, rounds: 32 } };
const size = process.argv.includes('--size')
	? process.argv[process.argv.indexOf('--size') + 1]
	: 's';
const P = SIZES[size];
const cap = await Capture.fromArgs({
	adapter: 'folio-generalized',
	family: 'Folio',
	domain: 'regions',
	provenance: 'production',
	modulePath: '/d/folio-generalized/module.wasm',
	shipModule: true,
	notes: 'tests/c/generalized.c; words seeded from a 32-bit LCG, program() returns the sum carried on the wasm stack'
});
const memory = new WebAssembly.Memory({ initial: 2, maximum: 8192, shared: true });
const { instance } = await WebAssembly.instantiate(readFileSync(cap.meta.modulePath), {
	env: { memory }
});
const ex = instance.exports;
const A = 1 << 20; // above the module stack and data at the bottom of memory
const need = A + 4 * P.count;
const have = memory.buffer.byteLength / 65536;
const pages = Math.ceil(need / 65536);
if (pages > have) memory.grow(pages - have);
cap.boundary('init');

const dv = new DataView(memory.buffer);
let s = 0x2545f491;
for (let i = 0; i < P.count; i++) {
	s = (Math.imul(s, 1664525) + 1013904223) >>> 0;
	dv.setUint32(A + 4 * i, s, true);
}
cap.boundary('load', { ops: P.count });

const sum = ex.main(A, P.count, P.rounds) >>> 0;
cap.boundary('run', { ops: P.count });

const region = new Uint8Array(memory.buffer, A, 4 * P.count);
const text = `generalized count ${P.count} sum ${sum} region ${sha256(region)}\n`;
const correctness = cap.compare(
	text,
	here,
	'sum and the sha256 of the final word region equal a python3 port of tests/c/generalized.c',
	'txt'
);
cap.finish({ correctness, metrics: { input_bytes: 4 * P.count, ops: P.count } });
