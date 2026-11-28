import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { corpus } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));
const pats = [/\b[a-c][a-z]{2}\b/g, /(\w)\1/g, /x[a-z]+q/g, /\b(?:ab|cd)\w*e\b/g];
const params = JSON.parse(readFileSync(join(here, 'params.json'), 'utf8'));
for (const [size, P] of Object.entries(params) as [string, { bytes: number }][]) {
	const t = corpus(P.bytes).toString('latin1');
	const counts = pats.map((p) => [...t.matchAll(p)].length);
	writeFileSync(
		join(here, 'golden', size + '.json'),
		JSON.stringify({ result: counts.join(',') })
	);
	console.log(size, counts);
}
