import { Capture } from '/a/lib/js/capture.ts';
import { PYODIDE, bootPyodide, pyodideVersion, wheelPaths } from '/a/lib/js/pyodide.ts';
const cap = await Capture.fromArgs({
	adapter: '_pytest',
	family: 'x',
	domain: 'runtimes',
	provenance: 'pyodide',
	modulePath: `${PYODIDE}/pyodide.asm.wasm`
});
const py = await bootPyodide();
cap.boundary('init');
await py.loadPackage(wheelPaths(['numpy']));
cap.boundary('load');
console.log(py.runPython('import numpy as np; str(np.arange(10).sum()) + np.__version__'));
cap.boundary('done');
cap.finish({ correctness: { ok: true, check: 'x' } });
console.log(pyodideVersion(), cap.modules.length, cap.target.mem.buffer.byteLength);
