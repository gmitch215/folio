// l11 javascript host: one npm library (its browser or commonjs bundle) evaluated inside QuickJS (quickjs-emscripten
// release-sync wasm); the output text is compared with the golden from node (v8) evaluating the same script
// usage: node app.ts <adapter dir> --size <s|m> --out <dir>
import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { buildScript } from '/a/lib-hosts/js/build.ts';
import { Capture } from '/a/lib/js/capture.ts';

const dir = process.argv[2];
const app = JSON.parse(readFileSync(`${dir}/app.json`, 'utf8'));
const root = '/d/quickjs-eval';
const cap = await Capture.fromArgs({
	adapter: app.id,
	family: app.family,
	domain: app.domain,
	provenance: 'npm',
	modulePath: `${root}/node_modules/@jitl/quickjs-wasmfile-release-sync/dist/emscripten-module.wasm`,
	shipModule: true,
	notes: app.notes,
	v2: true,
	moduleId: 'quickjs',
	role: 'runtime',
	identity: {
		runtime_family: 'quickjs',
		library_family: app.family,
		application_family: app.family,
		workload: app.id
	}
});
const params = JSON.parse(readFileSync(`${dir}/params.json`, 'utf8'))[cap.meta.size];
const { getQuickJS } = createRequire(root + '/')('quickjs-emscripten');
const QuickJS = await getQuickJS();
const vm = QuickJS.newContext();
cap.boundary('init');

const script = buildScript({
	lib: `/d/${app.id}/pkg/${app.lib}`,
	prelude: '/a/lib-hosts/js/prelude.js',
	workload: `${dir}/workload.js`,
	params
});
const run = (code) => {
	const r = vm.evalCode(code);
	if (r.error) throw new Error(JSON.stringify(vm.dump(r.error)));
	const v = vm.dump(r.value);
	r.value.dispose();
	return v;
};
run(script);
cap.boundary('load');

const phases = run('PHASES');
for (const p of phases) {
	run(`phase_${p}()`);
	cap.boundary(p, { ops: params.n ?? 0 });
}
cap.boundary('done', { ops: params.n ?? 0, last: true });
const output = run("OUT.join('\\n') + '\\n'");
const correctness = cap.compare(
	output,
	dir,
	`output text equals the golden computed by node (v8) evaluating the same script with the same pinned ${app.package}`,
	'txt'
);
vm.dispose();
cap.finish({ correctness, metrics: { input_bytes: params.input_bytes ?? 0, ops: params.n ?? 0 } });
