import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { lcg } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));
const params = JSON.parse(readFileSync(join(here, 'params.json'), 'utf8'));
for (const [size, P] of Object.entries(params) as [string, { n: number }][]) {
	const rng = lcg(808);
	const ab: [number, number][] = [];
	for (let i = 0; i < P.n; i++) ab.push([2 + (rng() % 97), rng() % 1000]);
	const run = (x: number) => {
		for (const [a, b] of ab) x = (x * a + b) % 1000003;
		return x;
	};
	const line = `${run(7)},${run(11)},2`;
	writeFileSync(
		join(here, 'golden', size + '.json'),
		JSON.stringify({ result: line + '\n' + line })
	);
	console.log(size, line);
}
