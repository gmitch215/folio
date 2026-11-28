// counts pages that differ between the first and last boundary of an output dir (4 KiB and 64 KiB pages)
// usage: node pagediff.ts <out-dir>
import { readFileSync } from 'node:fs';
import { join } from 'node:path';

const d = process.argv[2];
const m = JSON.parse(readFileSync(join(d, 'manifest.json'), 'utf8'));
const b = m.boundaries;
const a = readFileSync(join(d, b[0].file));
const z = readFileSync(join(d, b[b.length - 1].file));
for (const ps of [4096, 65536]) {
	const n = Math.max(a.length, z.length);
	let ch = 0;
	for (let o = 0; o < n; o += ps) {
		const pa = a.subarray(o, o + ps);
		const pz = z.subarray(o, o + ps);
		if (!pa.equals(pz)) ch++;
	}
	console.log(
		`${m.adapter}/${m.size} pages_changed_first_to_last page=${ps}: ${ch} of ${Math.ceil(n / ps)}`
	);
}
