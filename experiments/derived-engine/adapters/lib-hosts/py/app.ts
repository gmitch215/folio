// l11 pyodide host: runs one pure-python application (its wheels extracted into /d/<id>/site) under the
// installed Pyodide and compares the canonical result with the native golden
// usage: node app.ts <adapter dir> --size <s|m> --out <dir>
import { readFileSync } from 'node:fs';
import { Capture } from '/a/lib/js/capture.ts';
import { bootPyodide, PYODIDE, pyodideVersion } from '/a/lib/js/pyodide.ts';

const dir = process.argv[2];
const app = JSON.parse(readFileSync(`${dir}/app.json`, 'utf8'));
const cap = await Capture.fromArgs({
	adapter: app.id,
	family: app.family,
	domain: app.domain,
	provenance: 'pyodide',
	modulePath: `${PYODIDE}/pyodide.asm.wasm`,
	host: { name: 'pyodide', version: pyodideVersion() },
	notes: app.notes,
	v2: true,
	moduleId: 'pyodide',
	role: 'runtime',
	identity: {
		runtime_family: 'cpython',
		library_family: app.family,
		application_family: app.family,
		workload: app.id
	}
});
const py = await bootPyodide();
cap.boundary('init');
py.FS.mkdirTree('/site');
py.mountNodeFS('/site', `/d/${app.id}/site`);
py.runPython(
	`import json, sys\nsys.path.insert(0, '/site')\nsys.dont_write_bytecode = True\n${app.imports.map((m) => `import ${m}`).join('\n')}`
);
cap.boundary('load');
const params = JSON.parse(readFileSync(`${dir}/params.json`, 'utf8'))[cap.meta.size];
py.globals.set('PARAMS_JSON', JSON.stringify(params));
py.runPython(readFileSync('/a/lib/py/gen.py', 'utf8'));
py.runPython(readFileSync('/a/lib-hosts/py/text.py', 'utf8'));
py.runPython(readFileSync(`${dir}/workload.py`, 'utf8'));
const phases = py.runPython('list(PHASES)').toJs();
for (const p of phases) {
	py.runPython(`phase_${p}()`);
	cap.boundary(p, { ops: py.runPython('OPS') });
}
cap.boundary('done', { ops: py.runPython('OPS'), last: true });
const got = py.runPython('json.dumps(RESULT, sort_keys=True)');
const correctness = cap.compare(
	got,
	dir,
	`result digest equals the golden computed by native python3 with the same pinned ${app.package} wheels`,
	'json'
);
cap.finish({
	correctness,
	metrics: { input_bytes: params.input_bytes ?? 0, ops: py.runPython('OPS') }
});
