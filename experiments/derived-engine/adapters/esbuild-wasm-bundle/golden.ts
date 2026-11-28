import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { lcg } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));
const params = JSON.parse(readFileSync(join(here, 'params.json'), 'utf8'));
for (const [size, P] of Object.entries(params) as [string, { mods: number; loop: number }][]) {
	const rng = lcg(2024);
	const ab: [number, number][] = [];
	for (let i = 0; i < P.mods; i++) ab.push([2 + (rng() % 97), rng() % 1000]);
	const f = (x: number) => {
		for (const [a, b] of ab) x = (x * a + b) % 1000003;
		return x;
	};
	let acc = 1;
	for (let i = 0; i < P.loop; i++) acc = (acc * 31 + i) % 1000003;
	const out = [7, 11, 13].map(f).join(',') + '\n' + String(acc + 2);
	writeFileSync(join(here, 'golden', size + '.json'), JSON.stringify({ result: out }));
	console.log(size, 'done');
}
