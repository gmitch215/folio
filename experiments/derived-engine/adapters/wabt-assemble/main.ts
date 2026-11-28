import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { Capture } from '/a/lib/js/capture.ts';
import { lcg } from '/a/lib/js/gen.ts';

const here = new URL('.', import.meta.url).pathname;
const dist = '/d/wabt-assemble/pkg';
const cap = await Capture.fromArgs({
	adapter: 'wabt-assemble',
	family: 'wabt',
	domain: 'dev-tools',
	provenance: 'npm',
	modulePath: '/d/wabt-assemble/module.wasm',
	shipModule: true
});
const wl = JSON.parse(readFileSync(here + 'workload.json', 'utf8'));
const { functions: K, probes: P } = wl.sizes[cap.meta.size];

const wabt = await createRequire(import.meta.url)(`${dist}/index.js`)();
cap.boundary('init');

// one exported function per line of wat: x * a, xor b, plus c, in i32; constants from lcg(1100)
const rng = lcg(1100);
const fns = [];
for (let i = 0; i < K; i++) fns.push([rng(), rng(), rng()]);
const wat =
	'(module\n' +
	fns
		.map(
			([a, b, c], i) =>
				`(func (export "f${i}") (param $x i32) (result i32) local.get $x i32.const ${a} i32.mul i32.const ${b} i32.xor i32.const ${c} i32.add)`
		)
		.join('\n') +
	')\n';
cap.boundary('generate', { ops: K });

const mod = wabt.parseWat('funcs.wat', wat);
const bin = mod.toBinary({}).buffer;
mod.destroy();
cap.boundary('assemble', { ops: K });

const { instance } = await WebAssembly.instantiate(bin, {});
const lines = [];
for (let i = 0; i < K; i++) {
	for (let p = 0; p < P; p++) {
		const x = (i * 7 + p * 1000003) % 16777216;
		lines.push(`${i} ${p} ${x} ${instance.exports[`f${i}`](x)}`);
	}
}
cap.boundary('run', { ops: K * P });

const output = lines.join('\n') + '\n';
cap.boundary('done', { ops: K * P, last: true });

const correctness = cap.compare(
	output,
	here,
	'i32 results of every assembled function equal the golden from python3 integer arithmetic',
	'txt'
);
cap.finish({ correctness, metrics: { input_bytes: wat.length, ops: K * P } });
