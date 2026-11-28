// node port of tests/c/generalized.c over the generator in main.ts; writes golden/<size>.json
import { createHash } from 'node:crypto';
import { mkdirSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const SIZES: Record<string, [number, number]> = { s: [20000, 32], m: [200000, 32] };

const kernel = (v: number, rounds: number) => {
	for (let r = 0; r < rounds; r++) {
		v = (v ^ (v << 13)) >>> 0;
		v = (v ^ (v >>> 17)) >>> 0;
		v = (v ^ (v << 5)) >>> 0;
	}
	return v;
};

for (const [size, [count, rounds]] of Object.entries(SIZES)) {
	let s = 0x2545f491;
	const words = new Array<number>(count);
	for (let i = 0; i < count; i++) {
		s = (Math.imul(s, 1664525) + 1013904223) >>> 0;
		words[i] = s;
	}
	let total = 7;
	for (let i = 0; i < count; i++) {
		words[i] = kernel(words[i], i & 1 ? rounds : rounds + 1);
		total = (total + i * 3) >>> 0;
	}
	const region = Buffer.alloc(4 * count);
	words.forEach((w, i) => region.writeUInt32LE(w, 4 * i));
	const text = `generalized count ${count} sum ${total} region ${createHash('sha256').update(region).digest('hex')}\n`;
	mkdirSync(join(here, 'golden'), { recursive: true });
	writeFileSync(join(here, 'golden', size + '.json'), JSON.stringify({ result: text }));
	process.stdout.write(`${size} ${text}`);
}
