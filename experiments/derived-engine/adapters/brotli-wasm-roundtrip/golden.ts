import { createHash } from 'node:crypto';
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { corpus } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));
const pfx = here.includes('brotli') ? 'q' : 'l';
const params = JSON.parse(readFileSync(join(here, 'params.json'), 'utf8'));
for (const [size, P] of Object.entries(params) as [string, { bytes: number; levels: number[] }][]) {
	const h = createHash('sha256').update(corpus(P.bytes)).digest('hex');
	const out = P.levels.map((q) => `${pfx}${q} ${h} true`);
	writeFileSync(join(here, 'golden', size + '.json'), JSON.stringify({ result: out.join('\n') }));
	console.log(size, 'done');
}
