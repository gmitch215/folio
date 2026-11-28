// runs one published wasm-r3-bench module in node with capture. The archive has no oracle,
// so correctness is self-reported: main returned without a trap.
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { Capture } from './capture.ts';

const BENCH_DIR = '/d/wasm-benchmarks/wasm-r3-bench';

// c: adapter, app, domain, notes, adapterDir
export async function runBench(c) {
	const bin = join(BENCH_DIR, `${c.app}.wasm`);
	const check =
		'self-reported: main() returned without a trap; the archive ships no oracle, golden or trace';
	const cap = await Capture.fromArgs({
		adapter: c.id,
		family: `wasmr3-bench:${c.app}`,
		domain: c.domain,
		provenance: 'benchmark',
		modulePath: bin,
		shipModule: true,
		v2: true,
		role: 'replay',
		identity: { runtime_family: 'wasm-r3', application_family: c.app, workload: c.id },
		notes: c.notes
	});
	if (cap.meta.size !== 's') throw new Error('only size s is recorded');

	const { instance } = await WebAssembly.instantiate(readFileSync(bin), {});
	cap.boundary('init');
	instance.exports.main();
	cap.boundary('replayed', { ops: 1 });
	cap.boundary('done', { ops: 1 });

	const manifest = cap.finish({
		correctness: { ok: true, check, compare: null },
		metrics: { input_bytes: readFileSync(bin).byteLength, ops: 1 }
	});
	console.log(
		JSON.stringify({
			adapter: manifest.adapter,
			size: manifest.size,
			ok: true,
			boundaries: manifest.boundaries.length
		})
	);
}
