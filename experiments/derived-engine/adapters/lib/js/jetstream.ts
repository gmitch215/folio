// runs one JetStream WebAssembly subtest in node with the capture harness.
// the subtest's benchmark.js runs unchanged; this file supplies the JetStream and Module globals
// and the emscripten glue, then captures memory at each iteration boundary.
import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { join } from 'node:path';
import vm from 'node:vm';
import { Capture } from './capture.ts';

// emscripten's FS.writeFile takes typed arrays, not ArrayBuffer
const bytesOf = (b) => new Uint8Array(b.buffer.slice(b.byteOffset, b.byteOffset + b.byteLength));

// c: adapter, domain, data (/d/<id>), glue, wasm, adapterDir, iterations, probe(Module) -> string,
// check, notes
export async function runJetStream(c) {
	const build = join(c.data, 'build');
	const cap = await Capture.fromArgs({
		adapter: c.adapter,
		family: 'JetStream',
		domain: c.domain,
		provenance: 'benchmark',
		modulePath: join(build, c.wasm),
		shipModule: true,
		notes: c.notes
	});
	const size = cap.meta.size;
	const iterations = c.iterations[size];
	if (!iterations) throw new Error(`no iteration count for size ${size}`);

	// emscripten's node branch reads these; a classic script has no module scope to take them from
	globalThis.require = createRequire(import.meta.url);
	globalThis.__dirname = build;
	globalThis.__filename = join(build, c.glue);
	globalThis.Module = {};
	globalThis.JetStream = {
		preload: { wasmBinary: c.wasm },
		getBinary: async (f) => bytesOf(readFileSync(join(build, f)))
	};
	vm.runInThisContext(readFileSync(join(build, c.glue), 'utf8'), { filename: c.glue });
	const bench = readFileSync(join(c.data, 'benchmark.js'), 'utf8');
	vm.runInThisContext(`${bench}\nglobalThis.__jsBenchmark = Benchmark;`, {
		filename: 'benchmark.js'
	});

	const b = new globalThis.__jsBenchmark();
	await b.init();
	await globalThis.setupModule(globalThis.Module);
	cap.boundary('load');

	const lines = [];
	const errors = [];
	for (let i = 1; i <= iterations; i++) {
		await b.runIteration();
		try {
			b.validate();
		} catch (e) {
			errors.push(String(e.message));
		}
		lines.push(c.probe(globalThis.Module));
		cap.boundary(`iter${i}`, { ops: i });
	}

	const output = lines.join('\n') + '\n';
	const cmp = cap.compare(output, c.adapterDir, c.check, 'txt');
	const ok = errors.length === 0 && cmp.ok;
	const manifest = cap.finish({
		correctness: {
			ok,
			check: c.check,
			compare: 'sha256',
			output: cmp.output,
			golden: cmp.golden,
			expected: cmp.expected,
			got: cmp.got,
			...(errors.length ? { validate_errors: errors } : {})
		},
		metrics: { input_bytes: readFileSync(join(build, c.wasm)).byteLength, ops: iterations }
	});
	console.log(
		JSON.stringify({ adapter: c.adapter, size, ok, boundaries: manifest.boundaries.length })
	);
	return manifest;
}
