// native golden for wabt-assemble: the i32 result of each generated function from integer arithmetic
// (wrap to 32 bits, then signed); run on paisley-park: node golden.ts (writes golden/<size>.json)
import { createHash } from 'node:crypto';
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { lcg } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));
const M = 0xffffffffn;
const wl = JSON.parse(readFileSync(join(here, 'workload.json'), 'utf8'));
for (const [size, p] of Object.entries(wl.sizes) as [
	string,
	{ functions: number; probes: number }
][]) {
	const rng = lcg(1100);
	const fns = Array.from({ length: p.functions }, () => [rng(), rng(), rng()]);
	const lines: string[] = [];
	fns.forEach(([a, b, c], i) => {
		for (let pp = 0; pp < p.probes; pp++) {
			const x = (i * 7 + pp * 1000003) % 16777216;
			let v = Number((BigInt(x) * BigInt(a)) & M) ^ b;
			v = (v + c) >>> 0;
			if (v >= 2 ** 31) v -= 2 ** 32;
			lines.push(`${i} ${pp} ${x} ${v}`);
		}
	});
	const text = lines.join('\n') + '\n';
	const h = createHash('sha256').update(text).digest('hex');
	writeFileSync(
		join(here, 'golden', size + '.json'),
		JSON.stringify({ sha256: h, functions: p.functions, probes: p.probes })
	);
	console.log(size, h);
}
