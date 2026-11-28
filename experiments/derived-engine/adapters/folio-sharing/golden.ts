// node port of tests/c/sharing.c over the op stream in main.ts; writes golden/<size>.json
import { createHash } from 'node:crypto';
import { mkdirSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const K = 65536;
const SIZES: Record<string, number> = { s: 300000, m: 3000000 };

for (const [size, N] of Object.entries(SIZES)) {
	let s = 0x2545f491;
	const nxt = () => {
		s = (Math.imul(s, 1664525) + 1013904223) >>> 0;
		return s;
	};
	const region = new Uint32Array(K);
	const transcript = Buffer.alloc(4 * N);
	for (let i = 0; i < N; i++) {
		const kind = nxt() % 4;
		const idx = nxt() % K;
		const val = nxt();
		let r = 0;
		if (kind === 0) region[idx] = val;
		else if (kind === 2) {
			r = region[idx];
			region[idx] = (region[idx] + val) >>> 0;
		} else r = region[idx];
		if (kind !== 0) transcript.writeUInt32LE(r, 4 * i);
	}
	const rb = Buffer.from(region.buffer);
	const text = `sharing ops ${N} transcript ${createHash('sha256').update(transcript).digest('hex')} region ${createHash('sha256').update(rb).digest('hex')}\n`;
	mkdirSync(join(here, 'golden'), { recursive: true });
	writeFileSync(join(here, 'golden', size + '.json'), JSON.stringify({ result: text }));
	process.stdout.write(`${size} ${text}`);
}
