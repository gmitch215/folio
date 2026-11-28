// native golden for pyodide-numpy: pure integer arithmetic (the values stay far below 2^53)
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { canon, sha } from '../lib/js/canon.ts';
import { lcg } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));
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
	const { n, L } = P;
	let r = lcg(7);
	const A = Array.from({ length: n }, () => Array.from({ length: n }, () => r() % 100));
	const B = Array.from({ length: n }, () => Array.from({ length: n }, () => r() % 100));
	const X = Array.from({ length: L }, () => r() % 10);
	const Y = Array.from({ length: L }, () => r() % 10);
	const res: Record<string, any> = {};
	const rsB = B.map((row) => row.reduce((a, b) => a + b, 0));
	const rowsC = A.map((row) => row.reduce((acc, a, k) => acc + a * rsB[k], 0));
	res.matmul = {
		sum: rowsC.reduce((a, b) => a + b, 0),
		trace: (() => {
			let t = 0;
			for (let i = 0; i < n; i++) for (let k = 0; k < n; k++) t += A[i][k] * B[k][i];
			return t;
		})(),
		rows: sha(rowsC.join(',')),
		head: Array.from({ length: 8 }, (_, j) => {
			let t = 0;
			for (let k = 0; k < n; k++) t += A[0][k] * B[k][j];
			return t;
		})
	};
	const Z = conv(X, Y);
	res.fft = { sum: Z.reduce((a, b) => a + b, 0), hash: sha(Z.join(',')), exact: true };
	r = lcg(99);
	res.solve = {
		xsum: Array.from({ length: P.m }, (_, i) => ((i * 7) % 13) - 6).reduce((a, b) => a + b, 0),
		equal: true,
		close: true
	};
	const cnt = new Map<number, number>();
	for (let i = 0; i < n; i++)
		for (let j = 0; j < n; j++) {
			const k = (A[i][j] * B[i][j]) % 97;
			cnt.set(k, (cnt.get(k) ?? 0) + 1);
		}
	const counts = Array.from({ length: 97 }, (_, k) => cnt.get(k) ?? 0);
	const top = Math.max(...counts);
	const flat = A.flat().sort((a, b) => a - b);
	res.hist = {
		counts: sha(counts.join(',')),
		argmax: counts.indexOf(top),
		unique: new Set(A.flat()).size,
		median: flat[Math.floor(flat.length / 2)]
	};
	writeFileSync(join(here, 'golden', size + '.json'), JSON.stringify({ result: canon(res) }));
	console.log(size, 'done');
}
