// native golden for pyodide-scipy: exact integer arithmetic and closed forms
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { canon, sha } from '../lib/js/canon.ts';
import { lcg } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));
const fact = (n: number) => {
	let f = 1n;
	for (let i = 2n; i <= BigInt(n); i++) f *= i;
	return f;
};
const comb = (n: number, k: number) => fact(n) / (fact(k) * fact(n - k));
const perm = (n: number, k: number) => fact(n) / fact(n - k);
const conv = (X: number[], Y: number[]) => {
	const out = new Array<number>(X.length + Y.length - 1).fill(0);
	X.forEach((x, i) =>
		Y.forEach((y, j) => {
			out[i + j] += x * y;
		})
	);
	return out;
};
const params = JSON.parse(readFileSync(join(here, 'params.json'), 'utf8'));
for (const [size, P] of Object.entries(params) as [string, { n: number; L: number; m: number }][]) {
	const { n, L, m } = P;
	const r = lcg(41);
	const ent = new Map<string, number>();
	for (let i = 0; i < n; i++) {
		for (let t = 0; t < 5; t++) {
			const c = r() % n;
			const v = 1 + (r() % 9);
			const key = `${i},${c}`;
			ent.set(key, (ent.get(key) ?? 0) + v);
		}
	}
	const xv = Array.from({ length: n }, () => r() % 10);
	const a = Array.from({ length: L }, () => r() % 10);
	const b = Array.from({ length: L }, () => r() % 10);
	const y = new Array<number>(n).fill(0);
	const yt = new Array<number>(n).fill(0);
	for (const [key, v] of ent) {
		const [i, c] = key.split(',').map(Number);
		y[i] += v * xv[c];
		yt[c] += v * xv[i];
	}
	const res: Record<string, any> = {
		sparse: {
			nnz: ent.size,
			sum: y.reduce((p, q) => p + q, 0),
			digest: sha(y.join(',')),
			sum_t: yt.reduce((p, q) => p + q, 0)
		}
	};
	const z = conv(a, b);
	res.convolve = { sum: z.reduce((p, q) => p + q, 0), digest: sha(z.join(',')), exact: true };
	res.linalg = {
		xsum: Array.from({ length: m }, (_, i) => ((i * 3) % 17) - 8).reduce((p, q) => p + q, 0),
		equal: true,
		pivots: m
	};
	res.special = {
		comb: String(comb(200, 100)),
		perm: String(perm(30, 12)),
		fact: String(fact(25))
	};
	res.quad = new Array(11).fill(true);
	res.linprog = { status: 0, fun: -7, x: [1, 3] };
	writeFileSync(join(here, 'golden', size + '.json'), JSON.stringify({ result: canon(res) }));
	console.log(size, 'done');
}
