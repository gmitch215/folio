// pages (4 KiB) that differ between the first and last boundary image of an adapter output
// usage: node pagediff.ts <out-dir>
import { readFileSync } from 'node:fs';
import { join } from 'node:path';

const root = process.argv[2];
const m = JSON.parse(readFileSync(join(root, 'manifest.json'), 'utf8'));
const file = (b: any) => b.file ?? b.files.heap;
const a = readFileSync(join(root, file(m.boundaries[0])));
const b = readFileSync(join(root, file(m.boundaries.at(-1))));
const P = 4096;
const n = Math.max(a.length, b.length);
let d = 0;
for (let o = 0; o < n; o += P) {
	if (!a.subarray(o, o + P).equals(b.subarray(o, o + P))) d++;
}
console.log(
	`${m.adapter}/${m.size} pages_changed=${d} of ${Math.ceil(n / P)} (first ${a.length} B, last ${b.length} B) ok=${m.correctness.ok}`
);
