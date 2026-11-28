// repeated-call mode for libFuzzer-style modules (WasmFuzz). Calls the export once per corpus
// input in sorted name order, with malloc and free around each call, and writes the bytes the module emits
// through the folio.emit import to out/emit.bin. Golden: sha256 of the native build's stdout over the same inputs.
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';
import { WASI } from 'node:wasi';

const sha = (b) => crypto.createHash('sha256').update(b).digest('hex');

export async function runFuzz({ cfg, cfgPath, size, sz, out }) {
	const here = path.dirname(cfgPath);
	const sub = (s) => s.replaceAll('{size}', size).replaceAll('{dir}', here);
	const fail = (m) => {
		console.error('harness: ' + m);
		process.exit(3);
	};
	const fz = cfg.fuzz;
	const modPath = sub(sz.module || cfg.module);
	const modBytes = fs.readFileSync(modPath);
	const moduleSha = sha(modBytes);
	if (cfg.module_sha256 !== moduleSha) fail('module sha mismatch ' + moduleSha);

	const dir = sub(sz.corpus);
	const names = fs.readdirSync(dir).sort();
	const inputs = names.slice(0, sz.inputs ?? names.length);
	if (inputs.length < 3) fail('corpus holds fewer than three inputs');
	// the harness keeps at most 64 boundaries (init, done and the periodic ones)
	const every = Math.max(fz.every, Math.ceil(inputs.length / 60));

	fs.mkdirSync(path.join(out, 'mem'), { recursive: true });
	fs.mkdirSync(path.join(out, 'out'), { recursive: true });
	const obsName = 'emit.bin';
	const obsFd = fs.openSync(path.join(out, 'out', obsName), 'w');

	const wasi = new WASI({
		version: 'preview1',
		args: [cfg.id],
		env: {},
		preopens: {},
		returnOnExit: true
	});
	let inst;
	const module = await WebAssembly.compile(modBytes);
	inst = await WebAssembly.instantiate(module, {
		wasi_snapshot_preview1: wasi.wasiImport,
		folio: {
			emit: (p, n) => fs.writeSync(obsFd, new Uint8Array(inst.exports.memory.buffer, p, n))
		}
	});
	wasi.initialize(inst);
	const malloc = inst.exports[fz.alloc ?? 'malloc'];
	const free = inst.exports[fz.free ?? 'free'];
	const target = inst.exports[fz.export ?? 'LLVMFuzzerTestOneInput'];

	const t0 = performance.now();
	const boundaries = [];
	let peakBytes = 0;
	const snap = (name, ops) => {
		const buf = inst.exports.memory.buffer;
		peakBytes = Math.max(peakBytes, buf.byteLength);
		const seq = boundaries.length;
		const file = 'mem/' + String(seq).padStart(4, '0') + '-' + name + '.mem';
		fs.writeFileSync(path.join(out, file), new Uint8Array(buf));
		boundaries.push({ seq, name, file, t_ms: +(performance.now() - t0).toFixed(1), ops });
	};

	let bytesIn = 0;
	let ran = 0;
	let nonzero = 0;
	let trap = null;
	snap('init', 0);
	for (const name of inputs) {
		const data = fs.readFileSync(path.join(dir, name));
		bytesIn += data.length;
		try {
			const p = malloc(data.length);
			new Uint8Array(inst.exports.memory.buffer, p, data.length).set(data);
			if (target(p, data.length) !== 0) nonzero++;
			free(p);
		} catch (e) {
			trap = String(e && e.stack ? e.stack : e).slice(0, 2000);
			break;
		}
		ran++;
		if (ran % every === 0 && ran < inputs.length) snap('i' + ran, ran);
	}
	snap('done', ran);
	const wallMs = performance.now() - t0;
	fs.closeSync(obsFd);

	const obsBuf = fs.readFileSync(path.join(out, 'out', obsName));
	const goldRel = sub(sz.golden || cfg.golden);
	const want = fs.readFileSync(path.join(here, goldRel), 'utf8').trim().split(/\s+/)[0];
	const got = sha(obsBuf);
	const ok = trap === null && got === want;
	if (cfg.ship_module) fs.copyFileSync(modPath, path.join(out, 'module.wasm'));
	const ru = process.resourceUsage();
	const manifest = {
		version: 1,
		adapter: cfg.id,
		size,
		family: cfg.family,
		domain: cfg.domain,
		provenance: cfg.provenance,
		host: { name: 'node', version: process.version },
		module_sha256: moduleSha,
		boundaries,
		correctness: {
			ok,
			check: cfg.check,
			compare: 'sha256',
			output: 'out/' + obsName,
			golden: goldRel,
			expected: want,
			got,
			exit_code: trap === null ? 0 : -1,
			...(trap === null ? {} : { stderr_tail: trap })
		},
		fuzz: {
			inputs: inputs.length,
			ran,
			every,
			nonzero_returns: nonzero,
			emitted_bytes: obsBuf.length
		},
		metrics: {
			input_bytes: bytesIn,
			ops: ran,
			wall_ms: +wallMs.toFixed(1),
			cpu_ms: +((ru.userCPUTime + ru.systemCPUTime) / 1000).toFixed(1),
			peak_pages: Math.ceil(peakBytes / 65536),
			fuel: null,
			host_rss_peak: ru.maxRSS * 1024,
			js_heap_used: process.memoryUsage().heapUsed
		}
	};
	fs.writeFileSync(path.join(out, 'manifest.json'), JSON.stringify(manifest, null, '\t'));
	if (!ok) console.error('correctness failed: ' + JSON.stringify(manifest.correctness));
}
