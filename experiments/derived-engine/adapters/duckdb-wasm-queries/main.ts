import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { Capture } from '/a/lib/js/capture.ts';

const here = new URL('.', import.meta.url).pathname;
const pkg = '/d/duckdb-wasm-queries/pkg';
const cap = await Capture.fromArgs({
	adapter: 'duckdb-wasm-queries',
	family: 'duckdb',
	domain: 'databases',
	provenance: 'npm',
	modulePath: `${pkg}/dist/duckdb-eh.wasm`,
	notes: '@duckdb/duckdb-wasm 1.33.1-dev57.0 eh bundle through the node blocking API (no worker)'
});
const P = JSON.parse(readFileSync(here + 'params.json', 'utf8'))[cap.meta.size];
const wl = JSON.parse(readFileSync(here + 'workload.json', 'utf8'));
const duckdb = createRequire(import.meta.url)(`${pkg}/dist/duckdb-node-blocking.cjs`);
const bundles = { eh: { mainModule: `${pkg}/dist/duckdb-eh.wasm`, mainWorker: null } };
const db = await duckdb.createDuckDB(bundles, new duckdb.VoidLogger(), duckdb.NODE_RUNTIME);
await db.instantiate(() => {});
db.open({});
const conn = db.connect();
cap.boundary('init');

for (const s of wl.setup) conn.query(s.replace('%N%', P.n));
cap.boundary('load', { ops: wl.setup.length });

const out = [];
let ops = 0;
for (const q of wl.queries) {
	const rows = conn
		.query(q)
		.toArray()
		.map((r) => Object.values(r.toJSON()).map(String).join('|'));
	out.push(q + '\n' + rows.join('\n'));
	ops++;
	if (ops === 3) cap.boundary('query', { ops });
}
conn.close();
db.reset?.();
cap.boundary('done', { ops, last: true });

const correctness = cap.compare(
	out.join('\n--\n'),
	here,
	'sql results equal python3 computed values'
);
cap.finish({ correctness, metrics: { input_bytes: P.n * 16, ops } });
