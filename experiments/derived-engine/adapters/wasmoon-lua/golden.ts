// native golden for wasmoon-lua: the same sort, fold, sampled values and gsub count in node;
// run on paisley-park: node golden.ts (writes golden/<size>.json)
import { createHash } from 'node:crypto';
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const wl = JSON.parse(readFileSync(join(here, 'workload.json'), 'utf8'));
for (const [size, p] of Object.entries(wl.sizes) as [string, { items: number }][]) {
	const N = p.items;
	const t = Array.from({ length: N }, (_, k) => ((k + 1) * 1103515245 + 12345) % 2147483648).sort(
		(a, b) => a - b
	);
	let S = 0;
	for (let i = 0; i < N; i++) S = (S * 31 + t[i]) % 1000000007;
	const step = Math.floor(N / 50);
	const R = Array.from({ length: 50 }, (_, i) => String(t[(i + 1) * step - 1])).join(',');
	const G = Math.floor(N / 10);
	const text = `${S} ${G} ${R}\n`;
	const h = createHash('sha256').update(text).digest('hex');
	writeFileSync(join(here, 'golden', size + '.json'), JSON.stringify({ sha256: h, items: N }));
	console.log(size, h);
}
