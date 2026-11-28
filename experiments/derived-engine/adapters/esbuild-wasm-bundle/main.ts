import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import vm from 'node:vm';
import { Capture } from '/a/lib/js/capture.ts';
import { lcg } from '/a/lib/js/gen.ts';

const here = new URL('.', import.meta.url).pathname;
const pkg = '/d/esbuild-wasm-bundle/pkg';
const cap = await Capture.fromArgs({
	adapter: 'esbuild-wasm-bundle',
	family: 'esbuild',
	domain: 'dev-tools',
	provenance: 'npm',
	modulePath: `${pkg}/esbuild.wasm`,
	notes: 'esbuild-wasm 0.28.2 browser build on the main thread (worker: false), virtual file system plugin'
});
const P = JSON.parse(readFileSync(here + 'params.json', 'utf8'))[cap.meta.size];
globalThis.self ??= globalThis;
const esbuild = createRequire(import.meta.url)(`${pkg}/lib/browser.js`);
await esbuild.initialize({
	wasmModule: new WebAssembly.Module(readFileSync(`${pkg}/esbuild.wasm`)),
	worker: false
});
cap.boundary('init');

const rng = lcg(2024);
const files = new Map();
for (let i = 0; i < P.mods; i++) {
	const a = 2 + (rng() % 97);
	const b = rng() % 1000;
	files.set(
		`m${i}`,
		i === 0
			? `export const f = (x) => (x * ${a} + ${b}) % 1000003;`
			: `import { f as g } from './m${i - 1}';\nexport const f = (x) => (g(x) * ${a} + ${b}) % 1000003;`
	);
}
files.set(
	'entry',
	`import { f } from './m${P.mods - 1}';\nglobalThis.__out = [f(7), f(11), f(13)].join(',');`
);
const ts = `type Pair = { a: number; b: number };
enum Mode { Plain = 1, Mixed = 2 }
function step<T extends number>(acc: T, i: number): number { return (acc * 31 + i) % 1000003; }
let acc: number = 1;
const p: Pair = { a: ${P.loop}, b: Mode.Mixed };
for (let i = 0; i < p.a; i++) acc = step(acc, i);
(globalThis as any).__out2 = acc + p.b;`;
const virtual = {
	name: 'virtual',
	setup(b) {
		b.onResolve({ filter: /.*/ }, (a) => ({
			path: a.path.replace(/^\.\//, ''),
			namespace: 'v'
		}));
		b.onLoad({ filter: /.*/, namespace: 'v' }, (a) => ({
			contents: files.get(a.path),
			loader: 'js'
		}));
	}
};
cap.boundary('load');

const bundled = await esbuild.build({
	entryPoints: ['entry'],
	bundle: true,
	write: false,
	format: 'iife',
	minify: true,
	plugins: [virtual]
});
const code = bundled.outputFiles[0].text;
cap.boundary('bundle', { ops: P.mods });

const tr = await esbuild.transform(ts, { loader: 'ts', minify: true });
cap.boundary('transform', { ops: P.mods + 1 });

const ctx = {};
vm.createContext(ctx);
vm.runInContext(code, ctx);
vm.runInContext(tr.code.replace(/\(globalThis\s*as\s*any\)/, 'globalThis'), ctx);
await esbuild.stop?.();
cap.boundary('done', { ops: P.mods + 2, last: true });

const correctness = cap.compare(
	`${ctx.__out}\n${ctx.__out2}`,
	here,
	'bundled and transformed programs evaluate to the values computed natively with python3',
	'txt'
);
cap.finish({ correctness, metrics: { input_bytes: files.size * 90, ops: P.mods + 2 } });
