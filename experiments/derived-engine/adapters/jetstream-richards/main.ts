// JetStream richards-wasm: the benchmark's own validate() checks the queue and hold counts
import { dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { runJetStream } from '../lib/js/jetstream.ts';

await runJetStream({
	adapter: 'jetstream-richards',
	domain: 'simulation',
	data: '/d/jetstream-richards',
	glue: 'richards.js',
	wasm: 'richards.wasm',
	adapterDir: dirname(fileURLToPath(import.meta.url)),
	iterations: { s: 1, m: 3 },
	probe: (M) => `qpktcount ${M._getQpktcount()} holdcount ${M._getHoldcount()}`,
	check: 'validate() counts per iteration equal the golden: native cc build of richards.c run for the same iterations',
	notes: 'JetStream 3.0 (WebKit/JetStream main 5fb9b49) workloads/richards-wasm; emscripten 1-tick scheduler; one setup per iteration; sizes are iteration counts (fixed 200000 tasks per iteration)'
});
