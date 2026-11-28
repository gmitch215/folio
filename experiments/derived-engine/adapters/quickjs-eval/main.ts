import { readFileSync, readdirSync } from 'node:fs';
import { createRequire } from 'node:module';
import { Capture } from '/a/lib/js/capture.ts';

const here = new URL('.', import.meta.url).pathname;
const root = '/d/quickjs-eval';
const cap = await Capture.fromArgs({
	adapter: 'quickjs-eval',
	family: 'quickjs',
	domain: 'runtimes',
	provenance: 'npm',
	modulePath: `${root}/node_modules/@jitl/quickjs-wasmfile-release-sync/dist/emscripten-module.wasm`,
	shipModule: true,
	notes: 'quickjs-emscripten 0.32.0 release-sync variant'
});
const P = JSON.parse(readFileSync(here + 'params.json', 'utf8'))[cap.meta.size];
const { getQuickJS } = createRequire(root + '/')('quickjs-emscripten');
const QuickJS = await getQuickJS();
cap.boundary('init');
const scripts = readdirSync(here + 'scripts')
	.sort()
	.map((f) => [
		f,
		readFileSync(`${here}scripts/${f}`, 'utf8').replace(/%N%/g, P.N).replace(/%FIB%/g, P.FIB)
	]);
cap.boundary('load');

const out = [];
let ops = 0;
for (const [name, code] of scripts) {
	const vm = QuickJS.newContext();
	const r = vm.evalCode(code);
	if (r.error) throw new Error(name + ': ' + JSON.stringify(vm.dump(r.error)));
	out.push(`${name}=${vm.dump(r.value)}`);
	r.value.dispose();
	vm.dispose();
	ops++;
	if (ops === 3) cap.boundary('compute', { ops });
}
cap.boundary('done', { ops, last: true });

const correctness = cap.compare(
	out.join('\n'),
	here,
	'script results equal node (v8) evaluation of the same scripts'
);
cap.finish({ correctness, metrics: { input_bytes: P.N * 8, ops } });
