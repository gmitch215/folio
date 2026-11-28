import { runWorkerd } from '/a/lib/js/workerd/host.ts';

const a = process.argv.slice(2);
const arg = (k, d) => (a.includes(k) ? a[a.indexOf(k) + 1] : d);
const size = arg('--size', process.env.FOLIO_SIZE ?? 's');
const out = arg('--out', process.env.FOLIO_OUT ?? '/out');
const here = new URL('.', import.meta.url).pathname;
const dist = '/d/sqljs-queries/pkg/dist';
const q = '/a/sqljs-queries';
const m = await runWorkerd({
	adapter: 'sqljs-workerd',
	family: 'sql.js',
	domain: 'databases',
	provenance: 'npm',
	size,
	out,
	adapterDir: here,
	check: 'sha256 of query results equals golden from python3 sqlite3 (shared with sqljs-queries)',
	modulePath: `${dist}/sql-wasm-browser.wasm`,
	moduleName: 'sql.wasm',
	workerFile: here + 'worker.js',
	modules: [
		{ name: 'shim.js', type: 'esModule', path: here + 'shim.js' },
		{ name: 'sqljs', type: 'commonJsModule', path: `${dist}/sql-wasm-browser.js` },
		{ name: 'workload', type: 'json', path: `${q}/workload.json` }
	]
});
console.log(m.correctness.ok ? 'ok' : 'FAILED correctness');
