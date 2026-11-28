import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const wl = JSON.parse(readFileSync(join(here, 'workload.json'), 'utf8'));
const params = JSON.parse(readFileSync(join(here, 'params.json'), 'utf8'));
for (const [size, P] of Object.entries(params) as [string, { n: number }][]) {
	const n = P.n;
	const ks = Array.from({ length: n }, (_, i) => (i * 7919) % 1000);
	const vs = Array.from({ length: n }, (_, i) => (i * 31) % 977);
	const w = Array.from({ length: 1000 }, (_, k) => (k * 13) % 17);
	const out: string[] = [];

	const g = new Map<number, number[]>();
	ks.forEach((k, i) => {
		const v = vs[i];
		const key = k % 10;
		const a = g.get(key) ?? [0, 0, 1e9, -1];
		a[0] += 1;
		a[1] += v;
		a[2] = Math.min(a[2], v);
		a[3] = Math.max(a[3], v);
		g.set(key, a);
	});
	out.push(
		wl.queries[0] +
			'\n' +
			[...g.keys()]
				.sort((x, y) => x - y)
				.map((k) => [k, ...g.get(k)!].join('|'))
				.join('\n')
	);

	const j = new Map<number, number[]>();
	ks.forEach((k, i) => {
		const v = vs[i];
		const key = w[k];
		const a = j.get(key) ?? [0, 0];
		a[0] += 1;
		a[1] += v;
		j.set(key, a);
	});
	out.push(
		wl.queries[1] +
			'\n' +
			[...j.keys()]
				.sort((x, y) => x - y)
				.map((k) => [k, ...j.get(k)!].join('|'))
				.join('\n')
	);

	const distinct = (xs: number[]) => new Set(xs).size;
	out.push(
		wl.queries[2] +
			'\n' +
			[
				distinct(vs),
				distinct(ks),
				new Set(Array.from({ length: n }, (_, i) => i % 4093)).size
			].join('|')
	);

	const top = Array.from({ length: n }, (_, i) => i)
		.sort((a, b) => vs[b] - vs[a] || a - b)
		.slice(0, 20);
	out.push(wl.queries[3] + '\n' + top.map((i) => `${i}|${vs[i]}`).join('\n'));

	const cnt = new Array(7).fill(0);
	for (const k of ks) cnt[k % 7] += 1;
	const rn = cnt.reduce((acc, c) => acc + Math.floor((c * (c + 1)) / 2), 0);
	out.push(wl.queries[4] + '\n' + rn);

	let sv = 0;
	let si = 0;
	ks.forEach((k, i) => {
		if (k >= 100 && k <= 600) {
			sv += vs[i] * vs[i];
			si += i % 17;
		}
	});
	out.push(wl.queries[5] + '\n' + `${sv}|${si}`);

	writeFileSync(
		join(here, 'golden', size + '.json'),
		JSON.stringify({ result: out.join('\n--\n') })
	);
	console.log(size, 'done');
}
