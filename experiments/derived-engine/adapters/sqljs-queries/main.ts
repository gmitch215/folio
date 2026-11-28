import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { Capture } from '/a/lib/js/capture.ts';
import { lcg, vocab } from '/a/lib/js/gen.ts';

const here = new URL('.', import.meta.url).pathname;
const dist = '/d/sqljs-queries/pkg/dist';
const cap = await Capture.fromArgs({
	adapter: 'sqljs-queries',
	family: 'sql.js',
	domain: 'databases',
	provenance: 'npm',
	modulePath: `${dist}/sql-wasm.wasm`,
	// a profile run declares its counter memory at every boundary (manifest v2)
	v2: Boolean(process.env.FOLIO_PROFILE_MODULE)
});
const wl = JSON.parse(readFileSync(here + 'workload.json', 'utf8'));
const n = wl.sizes[cap.meta.size];
const nUsers = Math.max(10, n / 10);

const initSqlJs = createRequire(import.meta.url)(`${dist}/sql-wasm.js`);
const SQL = await initSqlJs({ locateFile: (f) => `${dist}/${f}` });
const db = new SQL.Database();
for (const s of wl.schema) db.run(s);
cap.boundary('init');

const rng = lcg(12345);
const words = vocab(rng, 64);
const tags = ['ab', 'ba', 'ca', 'abc', 'zz', 'qq'];
let ops = 0;
db.run('begin');
const iu = db.prepare('insert into users values (?, ?, ?, ?, ?)');
for (let i = 1; i <= nUsers; i++) {
	iu.run([
		i,
		words[rng() % 64] + words[rng() % 64],
		rng() % 50,
		rng() % 1000,
		tags[rng() % tags.length] + (rng() % 100)
	]);
	ops++;
}
iu.free();
const ie = db.prepare('insert into events values (?, ?, ?, ?, ?)');
for (let i = 1; i <= n; i++) {
	ie.run([
		i,
		1 + (rng() % nUsers),
		rng() % 10,
		rng() % 1000,
		words[rng() % 64] + ' ' + words[rng() % 64] + ' ' + words[rng() % 64]
	]);
	ops++;
}
ie.free();
db.run('commit');
cap.boundary('load', { ops });

for (const s of wl.index) db.run(s);
cap.boundary('index', { ops });

const results = [];
const run = (sql) => {
	const r = db.exec(sql);
	ops++;
	results.push(sql + '\n' + (r[0] ? r[0].values.map((v) => v.join('|')).join('\n') : ''));
};
for (const q of wl.queries) run(q);
cap.boundary('query', { ops });

for (const s of wl.mutate) db.run(s);
ops += wl.mutate.length;
for (const q of wl.final) run(q);
cap.boundary('mutate', { ops });

db.run('vacuum');
const exported = db.export();
ops++;
cap.boundary('done', { ops, last: true });
db.close();

const correctness = cap.compare(
	results.join('\n--\n'),
	here,
	'sha256 of query results equals golden from python3 sqlite3'
);
correctness.ok = correctness.ok && exported.length > 0;
cap.finish({ correctness, metrics: { input_bytes: n * 40, ops } });
