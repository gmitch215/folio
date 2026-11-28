// writes the WasmFuzz corpora for the image, audio, compression and xml targets:
//   node gen_wf2.ts <lib> <out-dir> <tools-dir> [xml-test-dir]
// lib is webp, jpeg, flac, snappy or xml. Deterministic (fixed seeds); the encoders are the native builds of the
// same upstream sources (cwebp, cjpeg, flac). Inputs are written as 000000.bin ... so sorted order is creation order.
import { spawnSync } from 'node:child_process';
import {
	existsSync,
	mkdirSync,
	mkdtempSync,
	readdirSync,
	readFileSync,
	rmSync,
	statSync,
	writeFileSync
} from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { PyRandom } from './pyrandom.ts';

const [LIB, OUT, TOOLS, XMLTEST] = process.argv.slice(2);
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
	// keep the first 64 bytes so the container header still parses in most inputs
	const b = Buffer.from(input);
	for (let k = rng.randrange(1, 4); k > 0; k--) {
		if (b.length > 65) {
			// python evaluates the assigned value before the index
			const v = rng.randrange(256);
			b[rng.randrange(64, b.length)] = v;
		}
	}
	if (rng.random() < 0.2 && b.length > 128) {
		return b.subarray(0, rng.randrange(64, b.length));
	}
	return b;
}

function image(rng: Rng, w: number, h: number): Buffer {
	// smooth gradient plus blocks and noise, so both the DCT and the predictors have work to do
	const px = Buffer.alloc(w * h * 3);
	const fx = rng.random() * 0.2;
	rng.random();
	for (let y = 0; y < h; y++) {
		for (let x = 0; x < w; x++) {
			const o = (y * w + x) * 3;
			const n = rng.randrange(0, 40);
			px[o] = (Math.trunc(128 + 100 * (0.5 - 0.5 * (((x * fx) % 2) - 1))) + n) & 255;
			px[o + 1] = (Math.floor((x * 255) / Math.max(1, w - 1)) + n) & 255;
			px[o + 2] =
				(((x >> 3) + (y >> 3)) % 2
					? Math.floor((y * 255) / Math.max(1, h - 1))
					: rng.randrange(256)) & 255;
		}
	}
	return Buffer.concat([Buffer.from(`P6\n${w} ${h}\n255\n`), px]);
}

function encode(tool: string, args: string[], data: Buffer, suffix: string): Buffer | null {
	const d = mkdtempSync(join(tmpdir(), 'wf2-'));
	try {
		const src = join(d, 'in.ppm');
		writeFileSync(src, data);
		const dst = join(d, 'out' + suffix);
		const cmd =
			suffix === '.webp' ? [...args, '-o', dst, src] : [...args, '-outfile', dst, src];
		const r = spawnSync(tool, cmd, { stdio: 'pipe' });
		if (r.status !== 0 || !existsSync(dst)) return null;
		return readFileSync(dst);
	} finally {
		rmSync(d, { recursive: true, force: true });
	}
}

function webp(n: number): Buffer[] {
	const tool = join(TOOLS, 'cwebp');
	const rng = new PyRandom(21);
	const items: Buffer[] = [];
	while (items.length < n) {
		if (items.length > 0 && rng.random() < 0.3) {
			items.push(mutate(rng, items[rng.randrange(items.length)]));
			continue;
		}
		const w = rng.randrange(1, 320);
		const h = rng.randrange(1, 320);
		const args =
			rng.random() < 0.4
				? ['-quiet', '-lossless', '-z', String(rng.randrange(0, 10))]
				: [
						'-quiet',
						'-q',
						String(rng.randrange(1, 100)),
						'-m',
						String(rng.randrange(0, 7))
					];
		const b = encode(tool, args, image(rng, w, h), '.webp');
		if (b) items.push(b);
	}
	return items;
}

function jpeg(n: number): Buffer[] {
	const tool = join(TOOLS, 'cjpeg');
	const rng = new PyRandom(22);
	const items: Buffer[] = [];
	while (items.length < n) {
		if (items.length > 0 && rng.random() < 0.3) {
			items.push(mutate(rng, items[rng.randrange(items.length)]));
			continue;
		}
		const w = rng.randrange(1, 400);
		const h = rng.randrange(1, 400);
		const args = [
			'-quality',
			String(rng.randrange(10, 100)),
			'-sample',
			rng.choice(['1x1', '2x2', '2x1', '1x2'])
		];
		if (rng.random() < 0.3) args.push('-progressive');
		if (rng.random() < 0.2) args.push('-grayscale');
		const b = encode(tool, args, image(rng, w, h), '.jpg');
		if (b) items.push(b);
	}
	return items;
}

function flac(n: number): Buffer[] {
	const tool = join(TOOLS, 'flac');
	const rng = new PyRandom(23);
	const items: Buffer[] = [];
	const d = mkdtempSync(join(tmpdir(), 'wf2-'));
	try {
		for (let i = 0; i < n; i++) {
			if (items.length > 0 && rng.random() < 0.25) {
				items.push(mutate(rng, items[rng.randrange(items.length)]));
				continue;
			}
			const rate = rng.choice([8000, 22050, 44100, 48000, 96000]);
			const ch = rng.choice([1, 1, 2, 2, 3, 6]);
			const bps = rng.choice([8, 16, 24]);
			const frames = rng.randrange(1, 40000);
			const amp = (1 << (bps - 1)) - 1;
			const f = rng.random() * 0.05 + 0.001;
			const raw: number[] = [];
			for (let t = 0; t < frames; t++) {
				for (let c = 0; c < ch; c++) {
					const noise = rng.randrange(Math.floor(-amp / 50), Math.floor(amp / 50) + 1);
					let v = Math.trunc(amp * 0.6 * (0.8 * Math.sin(t * f * (c + 1))) + noise);
					v = Math.max(-amp, Math.min(amp - 1, v));
					if (bps === 8) {
						raw.push((v + 128) & 255);
					} else if (bps === 16) {
						raw.push(v & 255, (v >> 8) & 255);
					} else {
						// the python original keeps the low 16 bits of v in the top bytes of the 24-bit sample
						raw.push(0, v & 255, (v >> 8) & 255);
					}
				}
			}
			const wv = join(d, 'in.wav');
			const data = Buffer.from(raw);
			const fmt = Buffer.alloc(16);
			fmt.writeUInt16LE(1, 0);
			fmt.writeUInt16LE(ch, 2);
			fmt.writeUInt32LE(rate, 4);
			fmt.writeUInt32LE((rate * ch * bps) / 8, 8);
			fmt.writeUInt16LE((ch * bps) / 8, 12);
			fmt.writeUInt16LE(bps, 14);
			// the wave module cannot write 24-bit PCM, so the RIFF header is written here
			const u32 = (x: number) => {
				const b = Buffer.alloc(4);
				b.writeUInt32LE(x);
				return b;
			};
			const riff = Buffer.concat([
				Buffer.from('WAVE'),
				Buffer.from('fmt '),
				u32(fmt.length),
				fmt,
				Buffer.from('data'),
				u32(data.length),
				data
			]);
			writeFileSync(wv, Buffer.concat([Buffer.from('RIFF'), u32(riff.length), riff]));
			const of = join(d, 'out.flac');
			const level = String(rng.randrange(0, 9));
			const r = spawnSync(tool, ['-s', '-f', '-' + level, '-o', of, wv], { stdio: 'pipe' });
			if (r.status === 0 && existsSync(of)) items.push(readFileSync(of));
		}
	} finally {
		rmSync(d, { recursive: true, force: true });
	}
	return items;
}

function snappy(n: number): Buffer[] {
	const rng = new PyRandom(24);
	const words = [
		'the ',
		'quick ',
		'brown ',
		'fox ',
		'<tag attr="1">',
		'\x00\x01',
		'aaaaaaaa',
		'0123456789'
	].map((s) => Buffer.from(s, 'latin1'));
	const items: Buffer[] = [];
	for (let i = 0; i < n; i++) {
		if (items.length > 0 && rng.random() < 0.25) {
			items.push(mutate(rng, items[rng.randrange(items.length)]));
			continue;
		}
		const size = rng.choice([1, 7, 64, 300, 4096, 16384, 65536, 131072]);
		const kind = rng.randrange(3);
		let b: Buffer;
		if (kind === 0) {
			b = Buffer.alloc(size);
			for (let k = 0; k < size; k++) b[k] = rng.randrange(256);
		} else if (kind === 1) {
			const parts: Buffer[] = [];
			const count = Math.floor(size / 4) + 1;
			for (let k = 0; k < count; k++) parts.push(rng.choice(words));
			b = Buffer.concat(parts).subarray(0, size);
		} else {
			const seed = Buffer.alloc(8);
			for (let k = 0; k < 8; k++) seed[k] = rng.randrange(256);
			const rep = Buffer.concat(Array(Math.floor(size / 8) + 1).fill(seed));
			b = rep.subarray(0, size);
		}
		items.push(b);
	}
	return items;
}

function walkXml(dir: string, out: string[]) {
	const entries = readdirSync(dir, { withFileTypes: true }).sort((a, b) =>
		a.name < b.name ? -1 : a.name > b.name ? 1 : 0
	);
	for (const e of entries) {
		if (!e.isDirectory() && e.name.endsWith('.xml')) out.push(join(dir, e.name));
	}
	for (const e of entries) {
		if (e.isDirectory()) walkXml(join(dir, e.name), out);
	}
}

function xml(n: number): Buffer[] {
	const rng = new PyRandom(25);
	const files: string[] = [];
	if (XMLTEST && statSync(XMLTEST, { throwIfNoEntry: false })?.isDirectory()) {
		walkXml(XMLTEST, files);
	}
	const items: Buffer[] = [];
	for (const p of files.slice(0, n)) {
		const b = readFileSync(p);
		if (b.length > 0 && b.length <= 1 << 20) items.push(b);
	}
	while (items.length < n) items.push(genXml(rng));
	return items.slice(0, n);
}

function genXml(rng: Rng): Buffer {
	const parts = [
		'<?xml version="1.0" encoding="UTF-8"?>\n<!DOCTYPE doc [<!ENTITY e "entity &#38; text">]>\n<doc xmlns:x="urn:x">'
	];
	const el = (depth: number): string => {
		const name = rng.choice(['a', 'item', 'x:node', 'row', 'p']);
		let attrs = '';
		const nAttr = rng.randrange(3);
		for (let k = 0; k < nAttr; k++) {
			const an = rng.choice(['id', 'k', 'x:v']);
			const av = rng.choice(['1', 'two', '&amp;', '&e;']);
			attrs += ` ${an}="${av}"`;
		}
		if (depth > 3 || rng.random() < 0.3) {
			const body = rng.choice([
				'text',
				'&lt;&#x41;&gt;',
				'<![CDATA[raw <b>]]>',
				'<!-- c -->',
				'&e;',
				''
			]);
			return `<${name}${attrs}>${body}</${name}>`;
		}
		const nKids = rng.randrange(1, 4);
		let kids = '';
		for (let k = 0; k < nKids; k++) kids += el(depth + 1);
		return `<${name}${attrs}>${kids}</${name}>`;
	};
	const nTop = rng.randrange(1, 6);
	let top = '';
	for (let k = 0; k < nTop; k++) top += el(0);
	parts.push(top);
	parts.push('</doc>\n');
	return Buffer.from(parts.join(''), 'utf8');
}

const GEN: Record<string, (n: number) => Buffer[]> = { webp, jpeg, flac, snappy, xml };
const ID = 'wasmfuzz-' + LIB;

for (const [s, n] of Object.entries(SIZES)) {
	const items = GEN[LIB](n);
	write(join(OUT, ID, s), items);
	const total = items.reduce((acc, b) => acc + b.length, 0);
	console.log(ID, s, items.length, 'files', total, 'bytes');
}
