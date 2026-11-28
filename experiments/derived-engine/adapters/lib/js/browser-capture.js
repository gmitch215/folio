// capture for the page (port of capture.ts; same boundary and output shape)
// injected with addInitScript before any page script. the host sets globalThis.__folioSink
// (exposeBinding) and globalThis.__folioTarget (sha256 of the module to capture, or null).
(() => {
	const W = globalThis.WebAssembly;
	const sink = (m) => globalThis.__folioSink(m);
	const CH = 1 << 20;
	const hex = (b) => [...new Uint8Array(b)].map((x) => x.toString(16).padStart(2, '0')).join('');
	const sha = async (b) => hex(await crypto.subtle.digest('SHA-256', b));
	const target = globalThis.__folioTarget ?? null;
	const bytesOf = new WeakMap(); // module -> bytes
	const shaOf = new WeakMap(); // module -> sha256
	const t0 = performance.now();
	let inst = null;
	let mem = null;
	let seq = 0;
	let peakPages = 0;
	let shipped = false;

	const b64 = (u8) => {
		let s = '';
		for (let i = 0; i < u8.length; i += 0x8000)
			s += String.fromCharCode(...u8.subarray(i, i + 0x8000));
		return btoa(s);
	};
	const send = async (k, extra, buf) => {
		const u8 = new Uint8Array(buf);
		const total = Math.max(1, Math.ceil(u8.length / CH));
		for (let idx = 0; idx < total; idx++) {
			await sink({
				k,
				...extra,
				idx,
				total,
				size: u8.length,
				data: b64(u8.subarray(idx * CH, (idx + 1) * CH))
			});
		}
	};
	const read = async (src) => (src instanceof Response ? src : await src);
	const bufferOf = async (src) => {
		const r = await read(src);
		return r instanceof Response ? await r.clone().arrayBuffer() : r;
	};

	const adopt = async (instance, module, imports, bytes) => {
		const s = shaOf.get(module) ?? (await sha(bytes));
		shaOf.set(module, s);
		await sink({ k: 'module', sha: s, size: bytes.byteLength });
		if (inst || (target && s !== target)) return;
		const imp = W.Module.imports(module).find((i) => i.kind === 'memory');
		const exported = Object.values(instance.exports).filter((v) => v instanceof W.Memory);
		const m = (imp && imports?.[imp.module]?.[imp.name]) || exported[0];
		if (!m) return;
		inst = instance;
		mem = m;
		if (!shipped) {
			shipped = true;
			await send('module', { sha: s }, bytes);
		}
	};

	const origCompile = W.compile.bind(W);
	const origInstantiate = W.instantiate.bind(W);
	W.compile = async (src) => {
		const bytes = await bufferOf(src);
		const m = await origCompile(bytes);
		bytesOf.set(m, bytes);
		shaOf.set(m, await sha(bytes));
		return m;
	};
	W.instantiate = async (src, imports) => {
		if (src instanceof W.Module) {
			const instance = await origInstantiate(src, imports);
			await adopt(instance, src, imports, bytesOf.get(src));
			return instance;
		}
		const bytes = await bufferOf(src);
		const r = await origInstantiate(bytes, imports);
		bytesOf.set(r.module, bytes);
		await adopt(r.instance, r.module, imports, bytes);
		return r;
	};
	if (W.compileStreaming) {
		W.compileStreaming = async (src) => W.compile(await bufferOf(src));
	}
	if (W.instantiateStreaming) {
		W.instantiateStreaming = async (src, imports) =>
			W.instantiate(await bufferOf(src), imports);
	}

	const sample = () => {
		if (mem) peakPages = Math.max(peakPages, mem.buffer.byteLength / 65536);
	};

	const folio = {
		// snapshot memory 0 of the target module; ops is the application's own operation count
		async boundary(name, { ops = 0 } = {}) {
			if (!mem) throw new Error(`boundary ${name}: target module not instantiated`);
			sample();
			const image = mem.buffer.slice(0);
			const t_ms = Math.round((performance.now() - t0) * 10) / 10;
			await send('boundary', { seq, name, ops, t_ms }, image);
			seq++;
		},
		// the observable result, as raw bytes with an extension for the file name
		async output(ext, bytes) {
			await send(
				'output',
				{ ext },
				bytes instanceof ArrayBuffer
					? bytes
					: bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength)
			);
		},
		// the page's own check and the application's counters; the host adds the golden comparison
		async done({ ok, check, metrics = {} }) {
			sample();
			await sink({
				k: 'done',
				ok,
				check,
				metrics: {
					...metrics,
					peak_pages: Math.round(peakPages),
					wall_ms: Math.round(performance.now() - t0),
					js_heap_used: performance.memory?.usedJSHeapSize ?? null
				}
			});
			globalThis.__folioFinished = true;
		},
		sha
	};
	globalThis.folio = folio;
})();
