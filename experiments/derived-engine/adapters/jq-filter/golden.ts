// native golden for jq-filter: the system jq binary (jq 1.7 on paisley-park; jq-wasm is 1.8.2, so the filters
// are ones whose output does not change between those releases) run over the same seeded records;
// run on paisley-park: node golden.ts (writes golden/<size>.json)
import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { lcg, vocab } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));
const wl = JSON.parse(readFileSync(join(here, 'workload.json'), 'utf8'));
for (const [size, p] of Object.entries(wl.sizes) as [string, { records: number }][]) {
	const rng = lcg(700);
	const words = vocab(rng, 64);
	const recs: unknown[] = [];
	for (let i = 0; i < p.records; i++) {
		recs.push({
			id: i,
			name: words[rng() % 64] + words[rng() % 64],
			grp: rng() % 16,
			score: rng() % 1000
		});
	}
	const data = JSON.stringify(recs);
	const lines: string[] = [];
	for (const q of wl.filters as string[]) {
		const r = spawnSync('jq', ['-c', q], { input: data, encoding: 'utf8' });
		if (r.status !== 0) throw new Error(`jq failed on ${q}: ${r.stderr}`);
		lines.push(`${q} => ${r.stdout.replace(/\s+$/, '')}`);
	}
	const text = lines.join('\n') + '\n';
	const h = createHash('sha256').update(text).digest('hex');
	writeFileSync(
		join(here, 'golden', size + '.json'),
		JSON.stringify({ sha256: h, records: p.records, jq: '1.7' })
	);
	console.log(size, h);
}
