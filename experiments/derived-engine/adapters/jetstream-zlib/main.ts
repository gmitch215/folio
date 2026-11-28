// JetStream zlib-wasm: the benchmark's own validate() checks the round trip of the module bytes
import { createHash } from 'node:crypto';
import { dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { runJetStream } from '../lib/js/jetstream.ts';

await runJetStream({
	adapter: 'jetstream-zlib',
	domain: 'compression',
	data: '/d/jetstream-zlib',
	glue: 'zlib.js',
	wasm: 'zlib.wasm',
	adapterDir: dirname(fileURLToPath(import.meta.url)),
	iterations: { s: 1, m: 3 },
	probe: (M) =>
		`roundtrip ${createHash('sha256').update(M.FS.readFile('input.z.out')).digest('hex')}`,
	check: 'sha256 of the round-tripped file per iteration equals the golden: sha256 of the input module, computed by python3 hashlib',
	notes: 'JetStream 3.0 (WebKit/JetStream main 5fb9b49) workloads/zlib-wasm; the input is the module itself (zlib.wasm written to MEMFS), 10 compress and decompress cycles per iteration'
});
