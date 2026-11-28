// node port of tests/c/records.c over the generator in main.ts; writes golden/<size>.json
import { createHash } from 'node:crypto';
import { mkdirSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const M64 = (1n << 64n) - 1n;
const M32 = (1 << 32) - 1;
const SIZES: Record<string, number> = { s: 2000, m: 20000 };

const digestOne = (data: Uint8Array, length: number) => {
	const lanes = [0x9e3779b97f4a7c15n, 0xbf58476d1ce4e5b9n, 0x94d049bb133111ebn, BigInt(length)];
	for (let i = 0; i < data.length; i++) {
		const k = i & 3;
		const lane = ((lanes[k] ^ BigInt(data[i])) * 0x100000001b3n) & M64;
		lanes[k] = ((lane << 13n) | (lane >> 51n)) & M64;
	}
	const out = Buffer.alloc(32);
	for (let i = 0; i < 4; i++) out.writeBigUInt64LE(lanes[i], 8 * i);
	return out;
};

for (const [size, n] of Object.entries(SIZES)) {
	let s = 0x2545f491;
	const nxt = () => {
		s = (Math.imul(s, 1664525) + 1013904223) >>> 0;
		return s;
	};
	const lens = Array.from({ length: n }, () => nxt() % 4097);
	const parts: Buffer[] = [];
	for (let r = 0; r < n; r++) {
		const data = new Uint8Array(lens[r]);
		for (let j = 0; j < lens[r]; j++) data[j] = nxt() >>> 24;
		parts.push(digestOne(data, lens[r]));
	}
	const text = `records ${n} digests ${createHash('sha256').update(Buffer.concat(parts)).digest('hex')}\n`;
	mkdirSync(join(here, 'golden'), { recursive: true });
	writeFileSync(join(here, 'golden', size + '.json'), JSON.stringify({ result: text }));
	process.stdout.write(`${size} ${text}`);
}
