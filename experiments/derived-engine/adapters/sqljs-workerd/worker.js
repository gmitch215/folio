import wasmModule from 'sql.wasm';
import initSqlJs from 'sqljs';
import { findMemories, makeSink } from 'worker-sink.js';
import wl from 'workload';
import './shim.js';

const lcg = (seed) => {
	let x = seed >>> 0;
	return () => ((x = (Math.imul(x, 1664525) + 1013904223) >>> 0), x >>> 8);
};
const vocab = (rng, n) => {
	const out = [];
	for (let i = 0; i < n; i++) {
		let w = '';
		for (let j = 0, len = 3 + (rng() % 6); j < len; j++)
			w += String.fromCharCode(97 + (rng() % 26));
		out.push(w);
	}
	return out;
};

async function run(size) {
	const n = wl.sizes[size];
	const nUsers = Math.max(10, n / 10);
	let target = null;
	const SQL = await initSqlJs({
		instantiateWasm(imports, done) {
			const instance = new WebAssembly.Instance(wasmModule, imports);
			target = findMemories(wasmModule, imports, instance);
			done(instance);
			return instance.exports;
		}
	});
	const sink = makeSink(env, () => target);
	const db = new SQL.Database();
	for (const s of wl.schema) db.run(s);
	await sink.boundary('init');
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
	await sink.boundary('load', { ops });
	for (const s of wl.index) db.run(s);
	await sink.boundary('index', { ops });
	const results = [];
	const q = (sql) => {
		const r = db.exec(sql);
		ops++;
		results.push(sql + '\n' + (r[0] ? r[0].values.map((v) => v.join('|')).join('\n') : ''));
	};
	for (const s of wl.queries) q(s);
	await sink.boundary('query', { ops });
	for (const s of wl.mutate) db.run(s);
	ops += wl.mutate.length;
	for (const s of wl.final) q(s);
	await sink.boundary('mutate', { ops });
	db.run('vacuum');
	const exported = db.export();
	ops++;
	await sink.boundary('done', { ops, last: true });
	db.close();
	return {
		output: results.join('\n--\n'),
		extra_ok: exported.length > 0,
		metrics: { input_bytes: n * 40, ops, peak_pages: sink.pages(target.mem) }
	};
}

let env;
export default {
	async fetch(request, e) {
		env = e;
		const u = new URL(request.url);
		if (u.pathname === '/ping') return new Response('pong');
		try {
			return Response.json(await run(u.searchParams.get('size')));
		} catch (err) {
			return new Response(String(err.stack ?? err), { status: 500 });
		}
	}
};
