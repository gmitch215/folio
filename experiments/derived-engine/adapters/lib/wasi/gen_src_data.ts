// builds adapters-data/wasi-src inputs for the source-built adapters (deterministic, node stdlib only)
import { mkdirSync, readFileSync, readdirSync, statSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { crc32, deflateSync } from 'node:zlib';

const root = process.env.DERIVED_ROOT;
if (!root) throw new Error('DERIVED_ROOT is not set');
const D = root + '/adapters-data';
const S = D + '/wasi-shared';
const O = D + '/wasi-src';
mkdirSync(O, { recursive: true });

function* lcg(seed: number) {
	let x = seed;
	while (true) {
		x = (x * 16807) % 2147483647;
		yield x;
	}
}

const w = (name: string, data: Buffer | string) => writeFileSync(join(O, name), data);

const corpus = readFileSync(S + '/corpus.txt');
const wasm = readFileSync(S + '/python-3.12.0.wasm');
for (const [sz, n] of [
	['s', 2000000],
	['m', 6000000]
] as const) {
	w(`mix-${sz}.bin`, Buffer.concat([corpus.subarray(0, n), wasm.subarray(1000000, 1000000 + n)]));
}

const words = ['alpha', 'beta', 'gamma', 'delta', 'omega', 'sigma', 'kappa', 'theta'];
for (const [sz, n] of [
	['s', 40000],
	['m', 120000]
] as const) {
	const r = lcg(7);
	const next = () => r.next().value as number;
	const out = ['['];
	for (let i = 0; i < n; i++) {
		const nTags = next() % 5;
		const tags: string[] = [];
		for (let k = 0; k < nTags; k++) tags.push(`"${words[next() % 8]}"`);
		const tagStr = tags.join(',');
		const name = `${words[next() % 8]}-${next() % 1000}`;
		const score = `${next() % 1000}.${String(next() % 100).padStart(2, '0')}`;
		const a = next() % 50;
		const b = [next() % 9, next() % 9, next() % 9];
		const ok = next() & 1 ? 'true' : 'false';
		const note = next() % 7 === 0 ? 'null' : `"${'n'.repeat(next() % 20)}"`;
		out.push(
			`${i ? ',' : ''}{"id":${i},"name":"${name}","score":${score},"tags":[${tagStr}],"nested":{"a":${a},"b":[${b.join(',')}],"ok":${ok}},"note":${note}}`
		);
	}
	out.push(']');
	w(`big-${sz}.json`, out.join('\n') + '\n');
}

for (const [sz, n] of [
	['s', 60000],
	['m', 180000]
] as const) {
	const r = lcg(13);
	const next = () => r.next().value as number;
	const ne = Math.floor(n / 3);
	let ents = '';
	for (let k = 0; k < ne; k++) ents += `<!ENTITY e${k} "text-${k} &amp; more">`;
	const out = [
		'<?xml version="1.0"?>',
		`<!DOCTYPE catalog [<!ENTITY co "Example &amp; Sons">${ents}]>`,
		'<catalog>'
	];
	for (let i = 0; i < n; i++) {
		const a = words[next() % 8];
		const qty = next() % 500;
		const nm = words[next() % 8];
		const ent = next() % ne;
		const pr = next() % 900;
		const cents = next() % 100;
		const nTags = next() % 4;
		let tags = '';
		for (let k = 0; k < nTags; k++) tags += `<t>${words[next() % 8]}</t>`;
		out.push(
			`<item id="${i}" kind="${a}" qty="${qty}"><name>${nm} &co; &e${ent};</name><price cur="USD">${pr}.${String(cents).padStart(2, '0')}</price><tags>${tags}</tags><!-- row ${i} --></item>`
		);
	}
	out.push('</catalog>');
	w(`big-${sz}.xml`, out.join('\n') + '\n');
}

for (const [sz, n] of [
	['s', 60000],
	['m', 200000]
] as const) {
	const r = lcg(11);
	const next = () => r.next().value as number;
	const q = [
		'pragma temp_store = memory;',
		'create table t(id integer primary key, k integer, grp text, v integer, name text);',
		'create table g(grp text primary key, w integer);',
		'begin;'
	];
	for (let i = 0; i < 40; i++) {
		q.push(`insert into g values('g${String(i).padStart(2, '0')}',${i * 3 + 1});`);
	}
	for (let i = 0; i < n; i++) {
		const k = next() % 5000;
		const grp = next() % 40;
		const v = next() % 100000;
		const nm = words[next() % 8];
		const nn = next() % 1000;
		q.push(
			`insert into t values(${i},${k},'g${String(grp).padStart(2, '0')}',${v},'${nm}-${nn}');`
		);
	}
	q.push(
		'commit;',
		'create index tk on t(k);',
		'create index tg on t(grp, v);',
		'select grp, count(*), sum(v), max(k) from t group by grp order by grp;',
		'select g.grp, sum(t.v * g.w) from t join g on g.grp = t.grp where t.k < 2500 group by g.grp order by 2 desc, 1 limit 5;',
		'select k, count(*) from t group by k order by 2 desc, 1 limit 5;',
		"select count(*) from t where name like 'alpha%';",
		'delete from t where k % 3 = 0;',
		'select count(*), sum(k) from t;',
		'create virtual table f using fts5(name);',
		'insert into f select name from t;',
		"select count(*) from f where f match 'alpha';",
		'pragma integrity_check;'
	);
	w(`load-${sz}.sql`, q.join('\n') + '\n');
}

function chunk(t: string, d: Buffer): Buffer {
	const len = Buffer.alloc(4);
	len.writeUInt32BE(d.length);
	const body = Buffer.concat([Buffer.from(t, 'latin1'), d]);
	const crc = Buffer.alloc(4);
	crc.writeUInt32BE(crc32(body) >>> 0);
	return Buffer.concat([len, body, crc]);
}

function png(path: string, wd: number, ht: number, seed: number) {
	const r = lcg(seed);
	const next = () => r.next().value as number;
	const rows: Buffer[] = [];
	for (let y = 0; y < ht; y++) {
		const row = Buffer.alloc(1 + wd * 3);
		row[0] = 0;
		for (let x = 0; x < wd; x++) {
			const n = next() & 15;
			row[1 + x * 3] = (Math.floor((x * 255) / wd) + n) & 255;
			row[2 + x * 3] = (Math.floor((y * 255) / ht) + n) & 255;
			row[3 + x * 3] = ((x ^ y) + n) & 255;
		}
		rows.push(row);
	}
	const raw = Buffer.concat(rows);
	const ihdr = Buffer.alloc(13);
	ihdr.writeUInt32BE(wd, 0);
	ihdr.writeUInt32BE(ht, 4);
	ihdr[8] = 8;
	ihdr[9] = 2;
	const data = Buffer.concat([
		Buffer.from('89504e470d0a1a0a', 'hex'),
		chunk('IHDR', ihdr),
		chunk('IDAT', deflateSync(raw, { level: 6 })),
		chunk('IEND', Buffer.alloc(0))
	]);
	w(path, data);
}

png('img-s.png', 1024, 1024, 3);
png('img-m.png', 2048, 2048, 4);
for (const f of readdirSync(O).sort()) {
	console.log(f, statSync(join(O, f)).size);
}
w(
	'q.jq',
	`length as $n | map(select(.score > 500)) as $hi
| {n: $n, hi: ($hi | length), tags: (map(.tags | length) | add), top: (group_by(.name) | map({k: .[0].name, c: length}) | sort_by(-.c, .k) | .[0:3]), nested: (map(.nested.a) | add)}
`
);
