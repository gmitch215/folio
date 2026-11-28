// native golden for pyodide-sklearn: answers fixed by construction of the seeded data
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { canon } from '../lib/js/canon.ts';
import { lcg } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));
const W = [3, -2, 5, 0, 7];
const params = JSON.parse(readFileSync(join(here, 'params.json'), 'utf8'));
for (const [size, P] of Object.entries(params) as [string, { n: number }][]) {
	const n = P.n;
	const r = lcg(11);
	for (let i = 0; i < n * 5; i++) r();
	const lab = Array.from({ length: n }, () => r() % 4);
	const counts = [0, 1, 2, 3].map((c) => lab.filter((v) => v === c).length);
	const res = {
		linear: { coef: W, intercept: 11, close: true, pred: true },
		kmeans: { pure: true, distinct: true, sizes: [...counts].sort((a, b) => a - b) },
		logreg: { rows: counts[0] + counts[3], acc_exact: true },
		tree: { train: true, holdout: true, classes: [0, 1, 2, 3] },
		knn: { queries: Math.floor(n / 2), all_correct: true }
	};
	writeFileSync(join(here, 'golden', size + '.json'), JSON.stringify({ result: canon(res) }));
	console.log(size, 'done');
}
