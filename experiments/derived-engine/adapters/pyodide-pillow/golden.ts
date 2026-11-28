// native golden for pyodide-pillow: stdlib only; nearest and box reduce and luma use the integer
// rules documented for Pillow (Resample.c reduce, Convert.c ITU-R 601-2)
import { createHash } from 'node:crypto';
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { canon } from '../lib/js/canon.ts';
import { lcg } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));
const hb = (b: Uint8Array) => createHash('sha256').update(b).digest('hex');
const params = JSON.parse(readFileSync(join(here, 'params.json'), 'utf8'));
for (const [size, P] of Object.entries(params) as [string, { dim: number }][]) {
	const n = P.dim;
	const r = lcg(5);
	const raw = new Uint8Array(n * n * 3);
	for (let i = 0; i < n * n; i++) {
		const v = r();
		raw[3 * i] = v & 255;
		raw[3 * i + 1] = (v >> 8) & 255;
		raw[3 * i + 2] = (v >> 16) & 255;
	}
	const px = (x: number, y: number) => raw.subarray(3 * (y * n + x), 3 * (y * n + x) + 3);
	const res: Record<string, any> = { decode: { mode: 'RGB', size: [n, n], digest: hb(raw) } };
	const h = n >> 1;
	const down = new Uint8Array(h * h * 3);
	let o = 0;
	for (let y = 0; y < h; y++)
		for (let x = 0; x < h; x++) {
			down.set(px(2 * x + 1, 2 * y + 1), o);
			o += 3;
		}
	const up = new Uint8Array(128 * 128 * 3);
	o = 0;
	for (let y = 0; y < 128; y++)
		for (let x = 0; x < 128; x++) {
			up.set(px(x >> 1, y >> 1), o);
			o += 3;
		}
	const box = new Uint8Array(h * h * 3);
	o = 0;
	for (let y = 0; y < h; y++)
		for (let x = 0; x < h; x++) {
			const a = px(2 * x, 2 * y),
				b = px(2 * x + 1, 2 * y),
				c = px(2 * x, 2 * y + 1),
				d = px(2 * x + 1, 2 * y + 1);
			for (let k = 0; k < 3; k++) box[o++] = (a[k] + b[k] + c[k] + d[k] + 2) >> 2;
		}
	res.resize = { down: hb(down), up: hb(up), reduce: hb(box) };
	const gray = new Uint8Array(n * n);
	const rgba = new Uint8Array(n * n * 4);
	for (let i = 0; i < n * n; i++) {
		const R = raw[3 * i],
			G = raw[3 * i + 1],
			B = raw[3 * i + 2];
		gray[i] = (R * 19595 + G * 38470 + B * 7471 + 0x8000) >> 16;
		rgba.set([R, G, B, 255], 4 * i);
	}
	res.convert = { gray: hb(gray), rgba: hb(rgba), bands: ['R', 'G', 'B', 'A'] };
	res.encode = {
		png: hb(raw),
		bmp: hb(raw),
		jpeg: { size: [n, n], mode: 'RGB', nonempty: true }
	};
	writeFileSync(join(here, 'golden', size + '.json'), JSON.stringify({ result: canon(res) }));
	console.log(size, 'done');
}
