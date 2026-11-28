// wasm-r3-bench replay: the entry runs in lib/js/wasmr3-bench.ts
import { readFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { runBench } from '../lib/js/wasmr3-bench.ts';

const here = dirname(fileURLToPath(import.meta.url));
const meta = JSON.parse(readFileSync(join(here, 'adapter.json'), 'utf8'));
await runBench({ ...meta, adapterDir: here });
