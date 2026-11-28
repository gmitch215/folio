// native golden for pyodide-matplotlib: figimage passes the array through unchanged and the
// histogram counts are integer bins of the seeded data
import { createHash } from 'node:crypto';
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { canon } from '../lib/js/canon.ts';
import { lcg } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));
const params = JSON.parse(readFileSync(join(here, 'params.json'), 'utf8'));
for (const [size, P] of Object.entries(params) as [
	string,
	{ n: number; pts: number; figs: number }
][]) {
	const n = P.n;
	const r = lcg(31);
	const arr = Buffer.alloc(n * n * 4);
	for (let i = 0; i < n * n; i++) {
		const v = r();
		arr.set([v & 255, (v >> 8) & 255, (v >> 16) & 255, 255], 4 * i);
	}
	const data = Array.from({ length: P.pts }, () => r() % 100);
	const counts = new Array(20).fill(0);
	for (const v of data) counts[Math.floor(v / 5)] += 1;
	const res = {
		figimage: {
			signature: true,
			size: [n + 40, n + 40],
			region: createHash('sha256').update(arr).digest('hex')
		},
		plots: { count: P.figs, sizes: 1, dims: [640, 480], ink: true, open: 0 },
		hist: { counts, edges: 21 }
	};
	writeFileSync(join(here, 'golden', size + '.json'), JSON.stringify({ result: canon(res) }));
	console.log(size, 'done');
}
