// wasm-r3 replay of JetStream zlib: the merged replay.wasm runs in node under capture
import { readFileSync } from 'node:fs';
import { dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { Capture } from '../lib/js/capture.ts';

const here = dirname(fileURLToPath(import.meta.url));
const bin = '/d/wasm-r3/records/jetstream-zlib/s/bin_0/replay.wasm';
const ORIGINAL = 'de33feb3bf734853dc6119654671827c3302c1873ce0c06b28eb9b1be5d8f2d9';
const check =
	'sha256 of the guest memory after the replay returns equals the golden: sha256 of the browser run final guest memory (wasmr3-jetstream-zlib-oracle, in-page capture)';

const cap = await Capture.fromArgs({
	adapter: 'wasmr3-jetstream-zlib',
	family: 'wasmr3:jetstream-zlib',
	domain: 'compression',
	provenance: 'benchmark',
	modulePath: bin,
	shipModule: true,
	v2: true,
	role: 'replay',
	identity: {
		runtime_family: 'wasm-r3',
		application_family: 'JetStream',
		workload: 'wasmr3-jetstream-zlib',
		original_module_sha256: ORIGINAL
	},
	notes: `wasm-r3 (sola-st/wasm-r3 526cbd3) replay of JetStream zlib-wasm (WebKit/JetStream 5fb9b49, original zlib.wasm ${ORIGINAL}); recorded in Chromium 156 from the driver page, one iteration (size s); replay_gen output (merged single module, 0 imports, its own exported memory holds the guest state and the host emulation together, so no separate scaffold memory); a deterministic replay does not show the original application was deterministic`
});
if (cap.meta.size !== 's') throw new Error('only size s is recorded');

const { instance } = await WebAssembly.instantiate(readFileSync(bin), {});
cap.boundary('init');
instance.exports.main();
cap.boundary('replayed', { ops: 1 });
const cmp = cap.compare(Buffer.from(instance.exports.memory.buffer), here, check, 'bin');
cap.boundary('done', { ops: 1 });

const manifest = cap.finish({
	correctness: {
		ok: cmp.ok,
		check,
		compare: 'sha256',
		output: cmp.output,
		golden: cmp.golden,
		expected: cmp.expected,
		got: cmp.got
	},
	metrics: { input_bytes: readFileSync(bin).byteLength, ops: 1 }
});
console.log(
	JSON.stringify({
		adapter: manifest.adapter,
		size: manifest.size,
		ok: cmp.ok,
		boundaries: manifest.boundaries.length
	})
);
