import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const params = JSON.parse(readFileSync(join(here, 'params.json'), 'utf8'));
for (const [size, P] of Object.entries(params) as [string, { n: number }][]) {
	const n = P.n;
	const out = [
		`js ${n} ${n} false`,
		`js-edit ${n + 1} ${n + 1} false`,
		`py ${n} ${n} false`,
		`css ${n} ${2 * n} false`
	];
	writeFileSync(join(here, 'golden', size + '.json'), JSON.stringify({ result: out.join('\n') }));
	console.log(size, 'done');
}
