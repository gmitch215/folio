// native golden for highs-lp: minimum assignment cost from the Hungarian method, cross-checked against
// a bitmask DP where n is small; run on paisley-park: node golden.ts (writes golden/<size>.json)
import { createHash } from 'node:crypto';
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { lcg } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));

function hungarian(a: number[][]): number {
	const n = a.length;
	const inf = Number.POSITIVE_INFINITY;
	const u = new Array<number>(n + 1).fill(0);
	const v = new Array<number>(n + 1).fill(0);
	const p = new Array<number>(n + 1).fill(0);
	const way = new Array<number>(n + 1).fill(0);
	for (let i = 1; i <= n; i++) {
		p[0] = i;
		let j0 = 0;
		const minv = new Array<number>(n + 1).fill(inf);
		const used = new Array<boolean>(n + 1).fill(false);
		for (;;) {
			used[j0] = true;
			const i0 = p[j0];
			let delta = inf;
			let j1 = 0;
			for (let j = 1; j <= n; j++) {
				if (!used[j]) {
					const cur = a[i0 - 1][j - 1] - u[i0] - v[j];
					if (cur < minv[j]) {
						minv[j] = cur;
						way[j] = j0;
					}
					if (minv[j] < delta) {
						delta = minv[j];
						j1 = j;
					}
				}
			}
			for (let j = 0; j <= n; j++) {
				if (used[j]) {
					u[p[j]] += delta;
					v[j] -= delta;
				} else minv[j] -= delta;
			}
			j0 = j1;
			if (p[j0] === 0) break;
		}
		for (;;) {
			const j1 = way[j0];
			p[j0] = p[j1];
			j0 = j1;
			if (j0 === 0) break;
		}
	}
	return -v[0];
}

function bitmaskDp(a: number[][]): number | undefined {
	const n = a.length;
	const full = 1 << n;
	const best = new Array<number | undefined>(full).fill(undefined);
	best[0] = 0;
	for (let mask = 0; mask < full; mask++) {
		if (best[mask] === undefined) continue;
		let i = 0;
		for (let m = mask; m; m &= m - 1) i++;
		if (i >= n) continue;
		for (let j = 0; j < n; j++) {
			if (!((mask >> j) & 1)) {
				const nm = mask | (1 << j);
				const c = best[mask]! + a[i][j];
				if (best[nm] === undefined || c < best[nm]!) best[nm] = c;
			}
		}
	}
	return best[full - 1];
}

// the two oracles must agree where the DP is affordable; the sizes below are too large for it
for (let k = 0; k < 8; k++) {
	const rng = lcg(9000 + k);
	const c = Array.from({ length: 8 }, () => Array.from({ length: 8 }, () => 1 + (rng() % 1000)));
	if (hungarian(c) !== bitmaskDp(c)) throw new Error('hungarian and bitmask dp disagree');
}

const wl = JSON.parse(readFileSync(join(here, 'workload.json'), 'utf8'));
for (const [size, p] of Object.entries(wl.sizes) as [string, { n: number; instances: number }][]) {
	const n = p.n;
	const lines: string[] = [];
	for (let k = 0; k < p.instances; k++) {
		const rng = lcg(500 + k);
		const c = Array.from({ length: n }, () =>
			Array.from({ length: n }, () => 1 + (rng() % 1000))
		);
		const cost = hungarian(c);
		if (n <= 10 && cost !== bitmaskDp(c)) throw new Error('hungarian and bitmask dp disagree');
		lines.push(`${k} ${n} ${cost}`);
	}
	const text = lines.join('\n') + '\n';
	const h = createHash('sha256').update(text).digest('hex');
	writeFileSync(
		join(here, 'golden', size + '.json'),
		JSON.stringify({ sha256: h, instances: p.instances, n })
	);
	console.log(size, h);
}
