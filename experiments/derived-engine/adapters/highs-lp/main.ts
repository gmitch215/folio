import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { Capture } from '/a/lib/js/capture.ts';
import { lcg } from '/a/lib/js/gen.ts';

const here = new URL('.', import.meta.url).pathname;
const dist = '/d/highs-lp/pkg/build';
const cap = await Capture.fromArgs({
	adapter: 'highs-lp',
	family: 'highs',
	domain: 'scientific',
	provenance: 'npm',
	modulePath: `${dist}/highs.wasm`,
	shipModule: true
});
const wl = JSON.parse(readFileSync(here + 'workload.json', 'utf8'));
const { instances, n } = wl.sizes[cap.meta.size];

const loader = createRequire(import.meta.url)(`${dist}/highs.js`);
const highs = await loader({ locateFile: (f) => `${dist}/${f}` });
cap.boundary('init');

// assignment cost matrices from seeded lcg; costs are integers in 1..1000
const costs = [];
for (let k = 0; k < instances; k++) {
	const rng = lcg(500 + k);
	const c = [];
	for (let i = 0; i < n; i++) {
		const row = [];
		for (let j = 0; j < n; j++) row.push(1 + (rng() % 1000));
		c.push(row);
	}
	costs.push(c);
}

// assignment LP in CPLEX LP format: each row and column sums to one, 0 <= x <= 1
const lpText = (c) => {
	const v = (i, j) => `x_${i}_${j}`;
	const lines = ['Minimize'];
	const obj = [];
	for (let i = 0; i < n; i++) for (let j = 0; j < n; j++) obj.push(`${c[i][j]} ${v(i, j)}`);
	lines.push(` obj: ${obj.join(' + ')}`, 'Subject To');
	for (let i = 0; i < n; i++) {
		const r = [];
		for (let j = 0; j < n; j++) r.push(v(i, j));
		lines.push(` r${i}: ${r.join(' + ')} = 1`);
	}
	for (let j = 0; j < n; j++) {
		const r = [];
		for (let i = 0; i < n; i++) r.push(v(i, j));
		lines.push(` c${j}: ${r.join(' + ')} = 1`);
	}
	lines.push('Bounds');
	for (let i = 0; i < n; i++) for (let j = 0; j < n; j++) lines.push(` 0 <= ${v(i, j)} <= 1`);
	lines.push('End');
	return lines.join('\n') + '\n';
};
const lps = costs.map(lpText);
cap.boundary('generate', { ops: instances });

const half = Math.floor(instances / 2);
const result = new Array(instances);
let exact = true;
let optimal = true;
const solveRange = (from, to) => {
	for (let k = from; k < to; k++) {
		const sol = highs.solve(lps[k]);
		const rounded = Math.round(sol.ObjectiveValue);
		if (sol.Status !== 'Optimal') optimal = false;
		if (Math.abs(sol.ObjectiveValue - rounded) > 1e-6) exact = false;
		result[k] = `${k} ${n} ${rounded}`;
	}
};
solveRange(0, half);
cap.boundary('solve_a', { ops: half });
solveRange(half, instances);
cap.boundary('solve_b', { ops: instances - half });

const output = result.join('\n') + '\n';
cap.boundary('done', { ops: instances, last: true });

const correctness = cap.compare(
	output,
	here,
	'optimal assignment LP objectives equal the golden minimum assignment cost from python3 (Hungarian, DP cross-check)',
	'txt'
);
correctness.ok = correctness.ok && optimal && exact;
cap.finish({ correctness, metrics: { input_bytes: instances * n * n * 4, ops: instances } });
