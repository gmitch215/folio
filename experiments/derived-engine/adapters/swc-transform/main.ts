import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import vm from 'node:vm';
import { Capture } from '/a/lib/js/capture.ts';
import { lcg } from '/a/lib/js/gen.ts';

const here = new URL('.', import.meta.url).pathname;
const pkg = '/d/swc-transform/pkg';
const cap = await Capture.fromArgs({
	adapter: 'swc-transform',
	family: 'swc',
	domain: 'dev-tools',
	provenance: 'npm',
	modulePath: `${pkg}/wasm_bg.wasm`,
	shipModule: true,
	notes: '@swc/wasm 1.16.22 nodejs build, TypeScript transform with and without minify'
});
const P = JSON.parse(readFileSync(here + 'params.json', 'utf8'))[cap.meta.size];
const swc = createRequire(import.meta.url)(pkg);
cap.boundary('init');

const rng = lcg(808);
let src = 'interface Pair { a: number; b: number }\nenum Mode { Plain = 1, Mixed = 2 }\n';
const names = [];
for (let i = 0; i < P.n; i++) {
	const a = 2 + (rng() % 97);
	const b = rng() % 1000;
	src += `function f${i}<T extends number>(x: T): number { const p: Pair = { a: ${a}, b: ${b} }; return (x * p.a + p.b) % 1000003; }\n`;
	names.push(`f${i}`);
}
src +=
	`const fs: Array<(x: number) => number> = [${names.join(', ')}];\nconst run = (s: number): number => { let x: number = s; for (const f of fs) x = f(x); return x; };\n` +
	'globalThis.__out = [run(7), run(11)].join(",") + "," + Mode.Mixed;\n';
cap.boundary('load', { ops: P.n });

const plain = swc.transformSync(src, {
	jsc: { parser: { syntax: 'typescript' }, target: 'es2020' }
});
cap.boundary('transform', { ops: P.n });
const mini = swc.transformSync(src, {
	jsc: {
		parser: { syntax: 'typescript' },
		target: 'es2020',
		minify: { compress: true, mangle: true }
	},
	minify: true
});
cap.boundary('minify', { ops: 2 * P.n });

const res = [];
for (const code of [plain.code, mini.code]) {
	const ctx = {};
	vm.createContext(ctx);
	vm.runInContext(code, ctx);
	res.push(ctx.__out);
}
cap.boundary('done', { ops: 2 * P.n, last: true });

const correctness = cap.compare(
	res.join('\n'),
	here,
	'plain and minified transform outputs evaluate to the values computed natively with python3'
);
cap.finish({ correctness, metrics: { input_bytes: src.length, ops: 2 * P.n } });
