// JetStream zlib browser run for the wasm-r3 golden: the original zlib.wasm, captured in page
(async () => {
	const f = globalThis.folio;
	const size = new URLSearchParams(location.search).get('size') ?? 's';
	const ITER = { s: 1, m: 3 }[size];
	const CHECK = 'final guest memory of the original zlib.wasm after the benchmark run';

	const load = (src) =>
		new Promise((ok, bad) => {
			const s = document.createElement('script');
			s.src = src;
			s.onload = ok;
			s.onerror = () => bad(new Error(`load ${src}`));
			document.head.append(s);
		});

	try {
		globalThis.Module = {};
		globalThis.JetStream = {
			preload: { wasmBinary: 'zlib.wasm' },
			getBinary: async (name) =>
				new Uint8Array(await (await fetch(`/app/build/${name}`)).arrayBuffer())
		};
		await load('/app/build/zlib.js');
		await load('/app/benchmark.js');
		const b = new Benchmark();
		await b.init();
		await setupModule(globalThis.Module);
		await f.boundary('init');
		let ok = true;
		for (let i = 1; i <= ITER; i++) {
			await b.runIteration();
			try {
				b.validate();
			} catch (e) {
				ok = false;
				console.error(String(e?.message ?? e));
			}
		}
		await f.boundary('done', { ops: ITER });
		await f.done({ ok, check: CHECK, metrics: {} });
	} catch (e) {
		console.error(String(e?.stack ?? e));
		await f.done({ ok: false, check: CHECK, metrics: {} });
	}
})();
