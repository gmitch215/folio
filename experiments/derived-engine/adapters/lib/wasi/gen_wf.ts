// writes the WasmFuzz corpora: node gen_wf.ts <lib> <out-dir> <cmark-spec.txt>
// lib is cmark, pcre2 or stb. Deterministic (fixed seeds); node stdlib only. Inputs are sorted by name, the harness
// and the native driver both read them in that order.
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { crc32, deflateSync } from 'node:zlib';
import { PyRandom } from './pyrandom.ts';

const [LIB, OUT, SPEC] = process.argv.slice(2);
const SIZES: Record<string, number> = { s: 150, m: 900 };
type Rng = PyRandom;

function write(d: string, items: Buffer[]) {
	mkdirSync(d, { recursive: true });
	items.forEach((b, i) => {
		if (b.length === 0) throw new Error('empty input');
		writeFileSync(join(d, String(i).padStart(6, '0') + '.bin'), b);
	});
}

function mutate(rng: Rng, input: Buffer): Buffer {
	// keep the first 64 bytes so headers still describe a sane size
	let b = Buffer.from(input);
	if (rng.random() < 0.5 && b.length > 128) {
		return b.subarray(0, rng.randrange(64, b.length));
	}
	for (let k = rng.randrange(1, 4); k > 0; k--) {
		if (b.length > 65) {
			// python evaluates the assigned value before the index
			const v = rng.randrange(256);
			b[rng.randrange(64, b.length)] = v;
		}
	}
	return b;
}

function cmark(n: number): Buffer[] {
	const spec = readFileSync(SPEC, 'utf8').replace(/\r\n?/g, '\n');
	const md = [...spec.matchAll(/^`{32} example\n([\s\S]*?)\n\.\n/gm)].map((m) =>
		Buffer.from(m[1], 'utf8')
	);
	const rng = new PyRandom(7);
	const opts = [0, 1 << 10, 1 << 2, (1 << 10) | (1 << 8) | (1 << 9)];
	const widths = [0, 72];
	const alpha = Buffer.from('*_[]()<>!#-`|~\n\t \\&;:"\'0a');
	const items: Buffer[] = [];
	for (let i = 0; i < n; i++) {
		let body: Buffer;
		if (i < md.length) {
			body = md[i];
		} else {
			body = Buffer.from(md[rng.randrange(md.length)]);
			for (let k = rng.randrange(1, 6); k > 0; k--) {
				const at = rng.randrange(body.length + 1);
				const ch = alpha[rng.randrange(alpha.length)];
				body = Buffer.concat([body.subarray(0, at), Buffer.from([ch]), body.subarray(at)]);
			}
		}
		const head = Buffer.alloc(8);
		head.writeInt32LE(opts[i % opts.length], 0);
		head.writeInt32LE(widths[i % 2], 4);
		items.push(Buffer.concat([head, body]));
	}
	return items;
}

const PCRE2_PATS = String.raw`a+b
(\d{3})-(\d{4})
^\w+@\w+\.\w+$
(a|ab)(c|bcd)(d*)
(?i)hello\s+world
(\w)\1
a(?=b)
(?<!x)y
(?:ab){2,4}
[^aeiou\s]+
\bcat\b
x*
(?>a+)b
a{2,}?
(foo|bar|baz)+
\p{Lu}+
\Qa.b\E
(?<name>\w+)=(?&name)
(a)|b
\d+(?:\.\d+)?
[[:alpha:]]+
(?m)^line\d$
.*?z
((a)(b))c\2
(
a{3,1}
[z-a]
\x{41}
(?|(a)|(b))\1
a\Kb
(?s)a.+?b
\s*,\s*
[\d.]+e\d+
^$
\R+
(?:\w+\s?)+!
(?=.*\d)(?=.*[a-z]).{6,}
\h+\v?
(ab|cd){1,3}?e
[^\x00-\x7f]+
(?P<x>.)(?P=x)`.split('\n');

function pcre2(n: number): Buffer[] {
	const rng = new PyRandom(11);
	const alpha = 'abcxyz 0123456789.-_@ABCfoobarbaz\n\t,=!:e';
	const items: Buffer[] = [];
	for (let i = 0; i < n; i++) {
		const flags = rng.randrange(32);
		let pat: string;
		if (i < PCRE2_PATS.length * 3) {
			pat = PCRE2_PATS[i % PCRE2_PATS.length];
		} else {
			const len = rng.randrange(1, 12);
			pat = '';
			for (let k = 0; k < len; k++) pat += rng.choice([...'ab()|*+?.[]^$\\d']);
		}
		const sLen = rng.randrange(0, 80);
		let subj = '';
		for (let k = 0; k < sLen; k++) subj += rng.choice([...alpha]);
		const p = Buffer.from(pat, 'utf8').subarray(0, 255);
		items.push(Buffer.concat([Buffer.from([flags, p.length]), p, Buffer.from(subj, 'utf8')]));
	}
	return items;
}

function paeth(a: number, b: number, c: number): number {
	const p = a + b - c;
	const pa = Math.abs(p - a);
	const pb = Math.abs(p - b);
	const pc = Math.abs(p - c);
	return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

function chunk(t: string, d: Buffer): Buffer {
	const len = Buffer.alloc(4);
	len.writeUInt32BE(d.length);
	const body = Buffer.concat([Buffer.from(t, 'latin1'), d]);
	const crc = Buffer.alloc(4);
	crc.writeUInt32BE(crc32(body) >>> 0);
	return Buffer.concat([len, body, crc]);
}

function png(rng: Rng, w: number, h: number, ct: number): Buffer {
	const ch = ({ 0: 1, 2: 3, 3: 1, 4: 2, 6: 4 } as Record<number, number>)[ct];
	const raw: number[] = [];
	let prev: number[] = new Array(w * ch).fill(0);
	for (let y = 0; y < h; y++) {
		const row: number[] = [];
		if (ct !== 3) {
			for (let x = 0; x < w * ch; x++) {
				row.push(rng.random() < 0.1 ? rng.randrange(256) : (x * 3 + y) & 255);
			}
		} else {
			for (let x = 0; x < w; x++) row.push(rng.randrange(16));
		}
		const f = rng.randrange(5);
		raw.push(f);
		for (let i = 0; i < row.length; i++) {
			const left = i >= ch ? row[i - ch] : 0;
			const up = prev[i];
			const ul = i >= ch ? prev[i - ch] : 0;
			const pred = [0, left, up, Math.floor((left + up) / 2), paeth(left, up, ul)][f];
			raw.push((row[i] - pred) & 255);
		}
		prev = row;
	}
	const ihdr = Buffer.alloc(13);
	ihdr.writeUInt32BE(w, 0);
	ihdr.writeUInt32BE(h, 4);
	ihdr[8] = 8;
	ihdr[9] = ct;
	const parts = [Buffer.from('89504e470d0a1a0a', 'hex'), chunk('IHDR', ihdr)];
	if (ct === 3) {
		const pal: number[] = [];
		for (let k = 0; k < 16 * 3; k++) pal.push(rng.randrange(256));
		parts.push(chunk('PLTE', Buffer.from(pal)));
	}
	parts.push(
		chunk('IDAT', deflateSync(Buffer.from(raw), { level: 6 })),
		chunk('IEND', Buffer.alloc(0))
	);
	return Buffer.concat(parts);
}

function bmp(rng: Rng, w: number, h: number): Buffer {
	const pad = (4 - ((w * 3) % 4)) % 4;
	const rows: Buffer[] = [];
	for (let y = 0; y < h; y++) {
		const r = Buffer.alloc(w * 3 + pad);
		for (let k = 0; k < w * 3; k++) r[k] = rng.randrange(256);
		rows.push(r);
	}
	const body = Buffer.concat(rows);
	const hdr = Buffer.alloc(14);
	hdr.write('BM', 0, 'latin1');
	hdr.writeUInt32LE(54 + body.length, 2);
	hdr.writeUInt32LE(54, 10);
	const info = Buffer.alloc(40);
	info.writeUInt32LE(40, 0);
	info.writeInt32LE(w, 4);
	info.writeInt32LE(h, 8);
	info.writeUInt16LE(1, 12);
	info.writeUInt16LE(24, 14);
	info.writeUInt32LE(body.length, 20);
	info.writeInt32LE(2835, 24);
	info.writeInt32LE(2835, 28);
	return Buffer.concat([hdr, info, body]);
}

function tga(rng: Rng, w: number, h: number, bpp: number, rle: boolean): Buffer {
	const n = w * h;
	const bytesPer = bpp / 8;
	let data: Buffer;
	if (rle) {
		const grp: Buffer[] = [];
		for (let k = 0; k < Math.floor(n / 3) + 1; k++) {
			const g = Buffer.alloc(bytesPer);
			for (let q = 0; q < bytesPer; q++) g[q] = rng.randrange(256);
			grp.push(g);
		}
		const px: Buffer[] = [];
		for (let i = 0; i < n; i++) px.push(grp[Math.floor(i / 3)]);
		const body: number[] = [];
		let i = 0;
		while (i < n) {
			let r = 1;
			while (i + r < n && px[i + r].equals(px[i]) && r < 128) r++;
			if (r >= 2) {
				body.push(0x80 | (r - 1), ...px[i]);
				i += r;
			} else {
				let j = i;
				while (j < n && j - i < 128 && (j + 1 >= n || !px[j + 1].equals(px[j]))) j++;
				body.push(j - i - 1, ...Buffer.concat(px.slice(i, j)));
				i = j;
			}
		}
		data = Buffer.from(body);
	} else {
		const px: Buffer[] = [];
		for (let i = 0; i < n; i++) {
			const g = Buffer.alloc(bytesPer);
			for (let q = 0; q < bytesPer; q++) g[q] = rng.randrange(256);
			px.push(g);
		}
		data = Buffer.concat(px);
	}
	const hdr = Buffer.alloc(18);
	hdr[2] = rle ? 10 : 2;
	hdr.writeUInt16LE(w, 12);
	hdr.writeUInt16LE(h, 14);
	hdr[16] = bpp;
	hdr[17] = 0x20;
	return Buffer.concat([hdr, data]);
}

function stb(n: number): Buffer[] {
	const rng = new PyRandom(13);
	const items: Buffer[] = [];
	const bytesOf = (count: number) => {
		const out = Buffer.alloc(count);
		for (let k = 0; k < count; k++) out[k] = rng.randrange(256);
		return out;
	};
	for (let i = 0; i < n; i++) {
		const k = i % 8;
		const w = rng.randrange(1, 96);
		const h = rng.randrange(1, 96);
		let b: Buffer;
		if (k === 0) {
			b = png(rng, w, h, rng.choice([0, 2, 4, 6]));
		} else if (k === 1) {
			b = png(rng, w, h, 3);
		} else if (k === 2) {
			b = bmp(rng, w, h);
		} else if (k === 3) {
			b = tga(rng, w, h, 24, false);
		} else if (k === 4) {
			b = tga(rng, w, h, 32, true);
		} else if (k === 5) {
			b = Buffer.concat([Buffer.from(`P6\n${w} ${h}\n255\n`), bytesOf(w * h * 3)]);
		} else if (k === 6) {
			const vals: string[] = [];
			for (let q = 0; q < w * h * 3; q++) vals.push(String(rng.randrange(256)));
			b = Buffer.from(`P3\n${w} ${h}\n255\n${vals.join(' ')}\n`);
		} else {
			b = png(rng, w, h, 0);
		}
		items.push(b);
	}
	for (let i = 0; i < Math.floor(n / 4); i++) {
		items.push(mutate(rng, items[rng.randrange(items.length)]));
	}
	return items;
}

const GEN: Record<string, (n: number) => Buffer[]> = { cmark, pcre2, stb };
for (const [size, n] of Object.entries(SIZES)) {
	const items = GEN[LIB](n);
	write(join(OUT, size), items);
	const total = items.reduce((s, b) => s + b.length, 0);
	console.log(LIB, size, items.length, 'inputs', total, 'bytes');
}
