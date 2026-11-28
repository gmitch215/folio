// native golden for rollup-bundle: the value at the end of each module chain from the same integer
// recurrence the bundles evaluate; run on paisley-park: node golden.ts (writes golden/<size>.json)
import { createHash } from 'node:crypto';
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const wl = JSON.parse(readFileSync(join(here, 'workload.json'), 'utf8'));
for (const [size, p] of Object.entries(wl.sizes) as [
	string,
	{ bundles: number; modules: number }
][]) {
	const B = p.bundles,
		N = p.modules;
	const lines: string[] = [];
	for (let k = 0; k < B; k++) {
		let v = k + 7;
		for (let i = 1; i < N; i++) v = (v * 31 + i + k) % 1000003;
		lines.push(`${k} ${N} ${v}`);
	}
	const text = lines.join('\n') + '\n';
	const h = createHash('sha256').update(text).digest('hex');
	writeFileSync(
		join(here, 'golden', size + '.json'),
		JSON.stringify({ sha256: h, bundles: B, modules: N })
	);
	console.log(size, h);
}
