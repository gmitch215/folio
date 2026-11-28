// native golden for resvg-render: paints the same opaque integer rectangles in order into an RGBA buffer
// and hashes the bytes; run on paisley-park: node golden.ts (writes golden/<size>.json)
import { createHash } from 'node:crypto';
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { lcg } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));
const wl = JSON.parse(readFileSync(join(here, 'workload.json'), 'utf8'));
for (const [size, p] of Object.entries(wl.sizes) as [
	string,
	{ width: number; height: number; rects: number }
][]) {
	const { width: W, height: H, rects: n } = p;
	const rng = lcg(900);
	const rects: number[][] = [];
	for (let i = 0; i < n; i++) {
		const w = 1 + (rng() % 64);
		const h = 1 + (rng() % 64);
		const x = rng() % (W - w);
		const y = rng() % (H - h);
		const r = rng() % 256;
		const g = rng() % 256;
		const b = rng() % 256;
		rects.push([x, y, w, h, r, g, b]);
	}
	const px = new Uint8Array(W * H * 4);
	for (const [x, y, w, h, r, g, b] of rects) {
		for (let row = y; row < y + h; row++) {
			for (let col = x; col < x + w; col++) px.set([r, g, b, 255], (row * W + col) * 4);
		}
	}
	const sha256 = createHash('sha256').update(px).digest('hex');
	writeFileSync(
		join(here, 'golden', size + '.json'),
		JSON.stringify({ sha256, width: W, height: H, rects: n })
	);
	console.log(size, sha256);
}
