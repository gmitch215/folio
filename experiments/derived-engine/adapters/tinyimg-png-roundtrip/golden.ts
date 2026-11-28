// node PNG reader for the tinyimg fixtures: unfilters 8-bit RGB and RGBA scanlines and hashes the
// pixels, which is what main.ts must reproduce after its lossless round trip; writes golden/<size>.json
import { createHash } from 'node:crypto';
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { inflateSync } from 'node:zlib';

const root = process.env.DERIVED_ROOT;
if (!root) throw new Error('DERIVED_ROOT is not set');
const here = import.meta.dirname;
const data = join(root, 'adapters-data/tinyimg-png-roundtrip/inputs');
const SIZES: Record<string, string[]> = {
	s: ['drupflare.png', 'winter_forest.png', 'steam.png'],
	m: ['drupflare.png', 'winter_forest.png', 'steam.png', 'forest.png', 'lil_bit.png']
};
const CHANNELS: Record<number, number> = { 2: 3, 6: 4 };

function paeth(a: number, b: number, c: number): number {
	const p = a + b - c;
	const pa = Math.abs(p - a);
	const pb = Math.abs(p - b);
	const pc = Math.abs(p - c);
	if (pa <= pb && pa <= pc) return a;
	return pb <= pc ? b : c;
}

function pixels(path: string): { w: number; h: number; ch: number; px: Buffer } {
	const d = readFileSync(path);
	if (!d.subarray(0, 8).equals(Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]))) {
		throw new Error(`not a png: ${path}`);
	}
	const w = d.readUInt32BE(16);
	const h = d.readUInt32BE(20);
	const bd = d[24];
	const ct = d[25];
	const il = d[28];
	if (!(bd === 8 && ct in CHANNELS && il === 0)) throw new Error(`${path} ${bd} ${ct} ${il}`);
	const idatParts: Buffer[] = [];
	let i = 8;
	while (i < d.length) {
		const n = d.readUInt32BE(i);
		if (d.subarray(i + 4, i + 8).toString('latin1') === 'IDAT') {
			idatParts.push(d.subarray(i + 8, i + 8 + n));
		}
		i += 12 + n;
	}
	const raw = inflateSync(Buffer.concat(idatParts));
	const ch = CHANNELS[ct];
	const stride = w * ch;
	const out = Buffer.alloc(stride * h);
	let prev = Buffer.alloc(stride);
	let pos = 0;
	for (let y = 0; y < h; y++) {
		const kind = raw[pos];
		const line = Buffer.from(raw.subarray(pos + 1, pos + 1 + stride));
		pos += 1 + stride;
		if (kind === 1) {
			for (let x = ch; x < stride; x++) line[x] = (line[x] + line[x - ch]) & 255;
		} else if (kind === 2) {
			for (let x = 0; x < stride; x++) line[x] = (line[x] + prev[x]) & 255;
		} else if (kind === 3) {
			for (let x = 0; x < stride; x++) {
				const left = x >= ch ? line[x - ch] : 0;
				line[x] = (line[x] + ((left + prev[x]) >> 1)) & 255;
			}
		} else if (kind === 4) {
			for (let x = 0; x < stride; x++) {
				const a = x >= ch ? line[x - ch] : 0;
				const c = x >= ch ? prev[x - ch] : 0;
				line[x] = (line[x] + paeth(a, prev[x], c)) & 255;
			}
		} else if (kind !== 0) {
			throw new Error(`filter ${kind}`);
		}
		line.copy(out, y * stride);
		prev = line;
	}
	return { w, h, ch, px: out };
}

for (const [size, names] of Object.entries(SIZES)) {
	let text = '';
	for (const f of names) {
		const { w, h, ch, px } = pixels(join(data, f));
		text += `${f} ${w} ${h} ${ch} ${createHash('sha256').update(px).digest('hex')}\n`;
	}
	mkdirSync(join(here, 'golden'), { recursive: true });
	writeFileSync(join(here, 'golden', size + '.json'), `{"result": ${JSON.stringify(text)}}`);
	process.stdout.write(size + ' ' + text);
}
