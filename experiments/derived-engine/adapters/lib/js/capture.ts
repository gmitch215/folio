// capture harness for node and bun
// usage in an adapter run script:
//   const cap = await Capture.fromArgs({ adapter, family, domain, provenance, modulePath });
//   ...load and run the package...; cap.boundary('init'); ...; cap.boundary('done', { ops });
//   cap.finish({ correctness: { ok, check, expected, got }, metrics: { input_bytes, ops } });
import { createHash } from 'node:crypto';
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { compareSha256 } from './compare.ts';

const sha256 = (b) => createHash('sha256').update(b).digest('hex');
const toBytes = (b) =>
	b instanceof ArrayBuffer
		? new Uint8Array(b)
		: new Uint8Array(b.buffer ?? b, b.byteOffset ?? 0, b.byteLength);
const HDR = 16 << 20; // counter memory header offset (engine/src/instr.h)

function hostInfo() {
	if (typeof Bun !== 'undefined') return { name: 'bun', version: Bun.version };
	return { name: 'node', version: process.version };
}

export class Capture {
	static async fromArgs(meta) {
		const a = process.argv.slice(2);
		const arg = (k) => (a.includes(k) ? a[a.indexOf(k) + 1] : undefined);
		const size = arg('--size') ?? process.env.FOLIO_SIZE ?? 's';
		const out = arg('--out') ?? process.env.FOLIO_OUT ?? '/out';
		return new Capture({ ...meta, size, out });
	}

	// meta: adapter, family, domain, provenance, modulePath, size, out; optional host, which
	// ('first' or 'last' instance of the target module), shipModule (write /out/module.wasm)
	constructor(meta) {
		this.meta = meta;
		this.out = meta.out;
		// sha256 alone when the module is built at runtime and no file holds it
		this.bytes = meta.modulePath ? readFileSync(meta.modulePath) : null;
		this.sha = this.bytes ? sha256(this.bytes) : meta.sha256;
		if (!this.sha) throw new Error('capture needs modulePath or sha256');
		this.profilePath = process.env.FOLIO_PROFILE_MODULE || null;
		this.profileBytes = this.profilePath ? readFileSync(this.profilePath) : null;
		this.modules = []; // { sha, size, memories: [name] } for every module seen
		this.modSha = new WeakMap();
		this.target = null; // { mem, counters }
		this.boundaries = [];
		this.seq = 0;
		this.peakPages = 0;
		this.rssPeak = 0;
		this.heapPeak = 0;
		this.t0 = performance.now();
		this.cpu0 = process.cpuUsage();
		this.counterNote = null;
		mkdirSync(join(this.out, 'mem'), { recursive: true });
		this.#install();
	}

	#register(module, bytes) {
		const sha = sha256(bytes);
		this.modSha.set(module, sha);
		// a module built at runtime has no file; keep the bytes seen so shipModule can write them
		if (sha === this.sha && !this.bytes && !this.seenBytes)
			this.seenBytes = Uint8Array.from(bytes);
		if (!this.modules.some((m) => m.sha === sha)) {
			this.modules.push({ sha, size: bytes.byteLength });
		}
		return sha;
	}

	// instrumented bytes replace the target module before it compiles
	#swap(src) {
		const bytes = toBytes(src);
		if (!this.profileBytes || sha256(bytes) !== this.sha) return { bytes, orig: bytes };
		return { bytes: this.profileBytes, orig: bytes };
	}

	#onInstance(instance, module, imports) {
		const sha = this.modSha.get(module);
		if (sha !== this.sha) return;
		if (this.target && this.meta.which !== 'last') return;
		const imp = WebAssembly.Module.imports(module).find((i) => i.kind === 'memory');
		let mem = imp ? imports?.[imp.module]?.[imp.name] : null;
		const mems = Object.entries(instance.exports).filter(
			([, v]) => v instanceof WebAssembly.Memory
		);
		if (!mem) {
			const m0 = mems.find(([k]) => k === 'memory') ?? mems[0];
			mem = m0 ? m0[1] : null;
		}
		if (!mem) return;
		// the instrumented module adds one memory; take it by its export name or the last export
		let counters = null;
		if (this.profileBytes) {
			const named = mems.find(([k]) => k === '__folio_counters');
			const extra = mems.filter(([, v]) => v !== mem);
			counters = (named ?? extra[extra.length - 1])?.[1] ?? null;
			if (!counters) this.counterNote = 'instrumented module exports no counter memory';
		}
		this.target = { mem, counters };
	}

	#install() {
		const W = globalThis.WebAssembly;
		const self = this;
		const origInstantiate = W.instantiate.bind(W);
		const origCompile = W.compile.bind(W);
		const OrigModule = W.Module;
		const OrigInstance = W.Instance;
		const read = async (src) => (src instanceof Response ? src : await src);

		W.Module = new Proxy(OrigModule, {
			construct(t, args) {
				const { bytes, orig } = self.#swap(args[0]);
				const m = Reflect.construct(t, [bytes]);
				self.#register(m, orig);
				return m;
			}
		});
		W.Instance = new Proxy(OrigInstance, {
			construct(t, args) {
				const i = Reflect.construct(t, args);
				self.#onInstance(i, args[0], args[1]);
				return i;
			}
		});
		W.compile = async (src) => {
			const { bytes, orig } = self.#swap(src);
			const m = await origCompile(bytes);
			self.#register(m, orig);
			return m;
		};
		W.instantiate = async (src, imports) => {
			if (src instanceof OrigModule) {
				const i = await origInstantiate(src, imports);
				self.#onInstance(i, src, imports);
				return i;
			}
			const { bytes, orig } = self.#swap(src);
			const r = await origInstantiate(bytes, imports);
			self.#register(r.module, orig);
			self.#onInstance(r.instance, r.module, imports);
			return r;
		};
		if (W.compileStreaming) {
			W.compileStreaming = async (src) => W.compile(await (await read(src)).arrayBuffer());
		}
		if (W.instantiateStreaming) {
			W.instantiateStreaming = async (src, imports) =>
				W.instantiate(await (await read(src)).arrayBuffer(), imports);
		}
	}

	#sample() {
		const m = process.memoryUsage();
		this.rssPeak = Math.max(this.rssPeak, m.rss);
		this.heapPeak = Math.max(this.heapPeak, m.heapUsed);
		if (this.target) {
			this.peakPages = Math.max(this.peakPages, this.target.mem.buffer.byteLength / 65536);
		}
	}

	#fileName(name, ext) {
		return `mem/${String(this.seq).padStart(4, '0')}-${name}.${ext}`;
	}

	// write memory 0 of the target module; last: also write the counters (profile jobs)
	boundary(name, { ops = 0, last = false } = {}) {
		if (!this.target)
			throw new Error(`boundary ${name}: target module ${this.sha} not instantiated`);
		const t_ms = performance.now() - this.t0;
		this.#sample();
		const file = this.#fileName(name, 'mem');
		writeFileSync(join(this.out, file), new Uint8Array(this.target.mem.buffer));
		this.boundaries.push({ seq: this.seq, name, file, t_ms: Math.round(t_ms * 10) / 10, ops });
		if (this.target.counters) this.#counters();
		this.seq++;
	}

	// profile jobs dump the counter memory at every boundary
	#counters() {
		const c = this.target?.counters;
		if (!c) return;
		const b = this.boundaries[this.boundaries.length - 1];
		const file = b.file.replace(/\.mem$/, '.counters');
		b.counters_file = file;
		const buf = new Uint8Array(c.buffer);
		writeFileSync(join(this.out, file), buf);
		const nsites =
			buf.byteLength >= HDR + 8
				? Number(new DataView(buf.buffer, buf.byteOffset).getBigUint64(HDR, true))
				: 0;
		this.profile = { file, nsites, boundary: b.seq };
	}

	// v2 shape: module list, memory list, per-boundary files, identity (opt-in until the
	// checker accepts version 2)
	#v2(m) {
		const id = this.meta.moduleId ?? 'main';
		m.version = 2;
		m.modules = [
			{ id, sha256: this.sha, role: this.meta.role ?? 'app' },
			// the checker takes at most 16 modules: the 15 largest others
			...this.modules
				.filter((x) => x.sha !== this.sha)
				.sort((a, b) => b.size - a.size)
				.slice(0, 15)
				.map((x, i) => ({ id: `lib${i}`, sha256: x.sha, role: 'library' }))
		];
		m.memories = [{ id: 'heap', module: id, index: 0, kind: 'guest', shared: false }];
		const prof = this.boundaries.some((b) => b.counters_file);
		if (prof)
			m.memories.push({
				id: 'counters',
				module: id,
				index: 1,
				kind: 'counters',
				shared: false
			});
		for (const b of m.boundaries) {
			b.files = { heap: b.file };
			if (b.counters_file) b.files.counters = b.counters_file;
			delete b.file;
			delete b.counters_file;
		}
		m.identity = this.meta.identity ?? {
			application_family: this.meta.family,
			workload: this.meta.adapter
		};
		delete m.module_sha256;
	}

	// sha256 comparison of the observable result against golden/<size>.sha256 in the adapter dir
	compare(output, adapterDir, check, ext) {
		return compareSha256({
			out: this.out,
			size: this.meta.size,
			adapterDir,
			output,
			check,
			ext
		});
	}

	finish({ correctness, metrics = {} }) {
		this.#sample();
		const cpu = process.cpuUsage(this.cpu0);
		let rssPeak = this.rssPeak;
		try {
			rssPeak = Math.max(rssPeak, process.resourceUsage().maxRSS * 1024);
		} catch {
			// resourceUsage is missing on some runtimes
		}
		const m = {
			input_bytes: 0,
			ops: this.boundaries.at(-1)?.ops ?? 0,
			wall_ms: Math.round(performance.now() - this.t0),
			cpu_ms: Math.round((cpu.user + cpu.system) / 1000),
			peak_pages: Math.round(this.peakPages),
			fuel: null,
			host_rss_peak: rssPeak,
			js_heap_used: this.heapPeak,
			...metrics
		};
		const shipped = this.bytes ?? this.seenBytes;
		if (this.meta.shipModule && shipped) writeFileSync(join(this.out, 'module.wasm'), shipped);
		const manifest = {
			version: 1,
			adapter: this.meta.adapter,
			size: this.meta.size,
			family: this.meta.family,
			domain: this.meta.domain,
			provenance: this.meta.provenance,
			host: this.meta.host ?? hostInfo(),
			module_sha256: this.sha,
			boundaries: this.boundaries,
			correctness,
			metrics: m
		};
		if (this.profile) manifest.profile = this.profile;
		if (process.env.FOLIO_MANIFEST_V === '2' || this.meta.v2) this.#v2(manifest);
		if (this.counterNote) manifest.counter_note = this.counterNote;
		if (this.meta.notes) manifest.notes = this.meta.notes;
		writeFileSync(join(this.out, 'manifest.json'), JSON.stringify(manifest, null, '\t'));
		return manifest;
	}
}

export { sha256 };
