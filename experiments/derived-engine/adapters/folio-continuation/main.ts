// folio continuation workload: a long LCG run in steps of run(budget), one boundary per call
import { readFileSync } from 'node:fs';
import { Capture, sha256 } from '/a/lib/js/capture.ts';

const here = new URL('.', import.meta.url).pathname;
const TARGET = 200000;
const BUDGET = 50000;
const cap = await Capture.fromArgs({
	adapter: 'folio-continuation',
	family: 'Folio',
	domain: 'continuations',
	provenance: 'production',
	modulePath: '/d/folio-continuation/module.wasm',
	shipModule: true,
	notes: 'tests/c/continuation.c built by bun run build:c; 200000 steps in run(budget) calls, one boundary per call'
});
const bytes = readFileSync(cap.meta.modulePath);
const { instance } = await WebAssembly.instantiate(bytes);
const ex = instance.exports;
cap.boundary('init');

let done = 0;
let calls = 0;
while (!done) {
	done = ex.run(BUDGET);
	calls++;
	cap.boundary(done ? 'done' : 'r' + calls, { ops: ex.get_steps() });
}

// the static state struct is { u64 lcg; u32 steps; u32 cells[262144] }: find steps (8-aligned) = TARGET
const dv = new DataView(ex.memory.buffer);
let p = -1;
for (let o = 8; o + 4 + 4 * 262144 <= dv.byteLength; o += 8) {
	if (dv.getUint32(o, true) === TARGET) {
		p = o;
		break;
	}
}
let text;
if (p < 0) {
	text = 'state struct not found\n';
} else {
	const steps = dv.getUint32(p, true);
	const lcg = dv.getBigUint64(p - 8, true);
	const cells = new Uint8Array(ex.memory.buffer, p + 4, 4 * 262144);
	text = `steps ${steps}\nlcg 0x${lcg.toString(16).padStart(16, '0')}\ncells ${sha256(cells)}\n`;
}

const correctness = cap.compare(
	text,
	here,
	'steps, final lcg and the cells array sha256 equal a native gcc build of tests/c/continuation.c',
	'txt'
);
cap.finish({ correctness, metrics: { input_bytes: 0, ops: ex.get_steps() } });
