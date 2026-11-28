import { scryptSync } from 'node:crypto';
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { tiled } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));
const params = JSON.parse(readFileSync(join(here, 'params.json'), 'utf8'));
for (const [size, P] of Object.entries(params) as [string, { log2n: number; count: number }][]) {
	const out = Array.from({ length: P.count }, (_, i) =>
		scryptSync(tiled(32, 1 + i), tiled(16, 100 + i), 32, {
			N: 2 ** P.log2n,
			r: 8,
			p: 1,
			maxmem: 2 ** 28
		}).toString('hex')
	);
	writeFileSync(join(here, 'golden', size + '.json'), JSON.stringify({ result: out.join('\n') }));
	console.log(size, 'done');
}
