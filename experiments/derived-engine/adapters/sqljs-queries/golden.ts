// computes golden/<size>.json with node:sqlite; run on paisley-park: node golden.ts
import { createHash } from 'node:crypto';
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { DatabaseSync } from 'node:sqlite';
import { fileURLToPath } from 'node:url';
import { lcg, vocab } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));
const wl = JSON.parse(readFileSync(join(here, 'workload.json'), 'utf8'));
for (const [size, n] of Object.entries(wl.sizes) as [string, number][]) {
	const nUsers = Math.max(10, Math.floor(n / 10));
	const db = new DatabaseSync(':memory:');
	for (const s of wl.schema as string[]) db.exec(s);
	const rng = lcg(12345);
	const words = vocab(rng, 64);
	const tags = ['ab', 'ba', 'ca', 'abc', 'zz', 'qq'];
	const iu = db.prepare('insert into users values (?,?,?,?,?)');
	for (let i = 1; i <= nUsers; i++) {
		const name = words[rng() % 64] + words[rng() % 64];
		const age = rng() % 50;
		const score = rng() % 1000;
		const tag = tags[rng() % tags.length] + String(rng() % 100);
		iu.run(i, name, age, score, tag);
	}
	const ie = db.prepare('insert into events values (?,?,?,?,?)');
	for (let i = 1; i <= n; i++) {
		const uid = 1 + (rng() % nUsers);
		const kind = rng() % 10;
		const val = rng() % 1000;
		const text = words[rng() % 64] + ' ' + words[rng() % 64] + ' ' + words[rng() % 64];
		ie.run(i, uid, kind, val, text);
	}
	for (const s of wl.index as string[]) db.exec(s);
	const out: string[] = [];
	const run = (sql: string) => {
		const rows = db.prepare(sql).all() as Record<string, unknown>[];
		out.push(sql + '\n' + rows.map((r) => Object.values(r).map(String).join('|')).join('\n'));
	};
	for (const q of wl.queries as string[]) run(q);
	for (const s of wl.mutate as string[]) db.exec(s);
	for (const q of wl.final as string[]) run(q);
	const h = createHash('sha256').update(out.join('\n--\n')).digest('hex');
	const sqlite = String((db.prepare('select sqlite_version() as v').get() as { v: string }).v);
	writeFileSync(join(here, 'golden', size + '.json'), JSON.stringify({ sha256: h, sqlite, n }));
	console.log(size, h);
	db.close();
}
