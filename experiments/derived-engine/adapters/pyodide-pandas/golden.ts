// native golden for pyodide-pandas: pure integer arithmetic over the same seeded rows
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { canon, sha } from '../lib/js/canon.ts';
import { lcg } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));
const params = JSON.parse(readFileSync(join(here, 'params.json'), 'utf8'));
for (const [size, P] of Object.entries(params) as [string, { rows: number; keys: number }][]) {
	const r = lcg(21);
	const n = P.rows;
	const rows: number[][] = [];
	for (let i = 0; i < n; i++) {
		const key = r() % P.keys;
		const dim = r() % 1000;
		const amount = r() % 10000;
		const qty = r() % 50;
		rows.push([i, key, dim, amount, qty]);
	}
	const dim: number[][] = [];
	for (let d = 0; d < 1000; d++) dim.push([d, r() % 12, r() % 100]);
	const sum = (xs: number[]) => xs.reduce((a, b) => a + b, 0);
	const res: Record<string, any> = {
		ingest: {
			rows: n,
			dim_rows: 1000,
			amount: sum(rows.map((x) => x[3])),
			qty: sum(rows.map((x) => x[4])),
			int_cols: ['id', 'key', 'dim', 'amount', 'qty'].sort()
		}
	};
	res.join = { rows: n, weighted: sum(rows.map((x) => x[3] * dim[x[2]][2])) };
	const agg = new Map<number, number[]>();
	for (const x of rows) {
		const reg = dim[x[2]][1];
		const a = agg.get(reg) ?? [0, 0, 1e9, -1, 0];
		a[0] += 1;
		a[1] += x[3];
		a[2] = Math.min(a[2], x[3]);
		a[3] = Math.max(a[3], x[3]);
		a[4] += x[4];
		agg.set(reg, a);
	}
	res.by_region = sha(
		[...agg.keys()]
			.sort((a, b) => a - b)
			.map((k) => [k, ...agg.get(k)!].join('|'))
			.join('\n')
	);
	const ks = new Map<number, number>();
	for (const x of rows) ks.set(x[1], (ks.get(x[1]) ?? 0) + x[3]);
	const keys = [...ks.keys()].sort((a, b) => a - b);
	res.by_key = { groups: ks.size, digest: sha(keys.map((k) => `${k}:${ks.get(k)}`).join(',')) };
	const top = [...rows].sort((a, b) => b[3] - a[3] || a[0] - b[0]).slice(0, 20);
	const amt = rows.map((x) => x[3]);
	let roll = 0;
	for (let i = 2; i < n; i++) roll += amt[i] + amt[i - 1] + amt[i - 2];
	res.sort = {
		top_ids: top.map((x) => x[0]),
		cum: sum(amt),
		roll,
		keylen: sum(rows.map((x) => String(x[1]).length))
	};
	writeFileSync(join(here, 'golden', size + '.json'), JSON.stringify({ result: canon(res) }));
	console.log(size, 'done');
}
