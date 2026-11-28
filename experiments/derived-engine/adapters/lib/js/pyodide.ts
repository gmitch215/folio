// pyodide host for adapters: boots the installed Pyodide under a Capture and loads local wheels
import { readFileSync } from 'node:fs';

export const PYODIDE = process.env.FOLIO_PYODIDE ?? '/opt/folio/pyodide';
export const WHEELS = '/d/pyodide';

// wheel file names for a package list come from /d/pyodide/wheels.json (dependency order)
export function wheelPaths(names) {
	const all = JSON.parse(readFileSync(`${WHEELS}/wheels.json`, 'utf8'));
	const byName = new Map(all.map((w) => [w.name, w]));
	const lock = JSON.parse(readFileSync(`${PYODIDE}/pyodide-lock.json`, 'utf8')).packages;
	const order = [];
	const add = (n) => {
		n = n.toLowerCase();
		if (order.includes(n)) return;
		for (const d of lock[n].depends) add(d);
		order.push(n);
	};
	names.forEach(add);
	return order.map((n) => {
		if (!byName.has(n)) throw new Error(`wheel for ${n} is not in ${WHEELS}`);
		return `${WHEELS}/${byName.get(n).file}`;
	});
}

export async function bootPyodide() {
	const { loadPyodide } = await import(`${PYODIDE}/pyodide.mjs`);
	const py = await loadPyodide({ indexURL: PYODIDE, stdout: () => {}, stderr: () => {} });
	return py;
}

export const pyodideVersion = () =>
	JSON.parse(readFileSync(`${PYODIDE}/package.json`, 'utf8')).version;

// runs one Pyodide adapter: dir holds params.json, workload.py (defines PHASES and phase_<name>(),
// fills RESULT) and golden/<size>.json ({ result }, canonical json from the native golden.ts)
export async function runPyAdapter({ id, family, domain, packages, imports, dir, notes }) {
	const { Capture } = await import('./capture.ts');
	const cap = await Capture.fromArgs({
		adapter: id,
		family,
		domain,
		provenance: 'pyodide',
		modulePath: `${PYODIDE}/pyodide.asm.wasm`,
		host: { name: 'pyodide', version: pyodideVersion() },
		notes,
		v2: true,
		moduleId: 'pyodide',
		role: 'runtime',
		identity: {
			runtime_family: 'cpython',
			library_family: family,
			application_family: family,
			workload: id.replace(/^pyodide-/, '')
		}
	});
	const py = await bootPyodide();
	cap.boundary('init');
	await py.loadPackage(wheelPaths(packages));
	py.runPython(`import json, sys\n${imports.map((m) => `import ${m}`).join('\n')}`);
	cap.boundary('load');
	const size = cap.meta.size;
	const params = JSON.parse(readFileSync(`${dir}/params.json`, 'utf8'))[size];
	py.globals.set('PARAMS_JSON', JSON.stringify(params));
	py.runPython(readFileSync('/a/lib/py/gen.py', 'utf8'));
	py.runPython(readFileSync(`${dir}/workload.py`, 'utf8'));
	const phases = py.runPython('list(PHASES)').toJs();
	for (const p of phases) {
		py.runPython(`phase_${p}()`);
		cap.boundary(p, { ops: py.runPython('OPS'), last: p === phases.at(-1) });
	}
	const got = py.runPython('json.dumps(RESULT, sort_keys=True)');
	const correctness = cap.compare(
		got,
		dir,
		'result digest equals golden computed with native python3',
		'json'
	);
	cap.finish({
		correctness,
		metrics: { input_bytes: params.input_bytes ?? 0, ops: py.runPython('OPS') }
	});
	return correctness.ok;
}
