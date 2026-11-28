// node oracle: the round trip must return the input module, so the golden is the module's own sha256
import { createHash } from 'node:crypto';
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const data = join(process.env.DERIVED_ROOT!, 'adapters-data', 'jetstream-zlib');
const sha = createHash('sha256')
	.update(readFileSync(join(data, 'build', 'zlib.wasm')))
	.digest('hex');
for (const [size, n] of [
	['s', 1],
	['m', 3]
] as [string, number][]) {
	const result = `roundtrip ${sha}\n`.repeat(n);
	const source = `node sha256 of build/zlib.wasm, ${n} iteration(s)`;
	writeFileSync(
		join(here, 'golden', size + '.json'),
		JSON.stringify({ result, source }, null, '\t')
	);
}
