import { createHash, createHmac } from 'node:crypto';
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { tiled } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));
const params = JSON.parse(readFileSync(join(here, 'params.json'), 'utf8'));
for (const [size, P] of Object.entries(params) as [string, { bytes: number; chain: number }][]) {
	const data = tiled(P.bytes);
	let d: Buffer = Buffer.alloc(32);
	for (let i = 0; i < P.chain; i++) {
		d = createHash('sha256')
			.update(Buffer.concat([d, Buffer.from([i & 255, (i >> 8) & 255, (i >> 16) & 255])]))
			.digest();
	}
	const out = {
		stream: createHash('sha256').update(data).digest('hex'),
		chain: d.toString('hex'),
		hmac: createHmac('sha256', data.subarray(0, 32)).update(data).digest('hex')
	};
	writeFileSync(
		join(here, 'golden', size + '.json'),
		JSON.stringify({ result: JSON.stringify(out) })
	);
	console.log(size, 'done');
}
