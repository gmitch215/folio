// the generated input pcm is the golden, because the flac round trip must return it exactly
import { createHash } from 'node:crypto';
import { mkdirSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const N = 3 * 44100;
const pcm = Buffer.alloc(2 * N);
for (let i = 0; i < N; i++) pcm.writeInt16LE(((i * 37 + ((i * i) % 997)) % 65536) - 32768, 2 * i);
const sha = createHash('sha256').update(pcm).digest('hex');
mkdirSync(join(here, 'golden'), { recursive: true });
for (const [size, n] of [
	['s', 1],
	['m', 3]
] as [string, number][]) {
	const result = `roundtrip ${sha} flac fLaC exit 0 0\n`.repeat(n);
	const source = `node sha256 of the generated input pcm (${N} samples), ${n} iteration(s)`;
	writeFileSync(
		join(here, 'golden', size + '.json'),
		JSON.stringify({ result, source }, null, '\t')
	);
}
