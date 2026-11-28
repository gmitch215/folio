// classic script: benchmark.js and the emscripten glue are globals, as in JetStream's own page
(async () => {
	const f = globalThis.folio;
	const size = new URLSearchParams(location.search).get('size') ?? 's';
	const ITER = { s: 5, m: 20, l: 60 }[size];
	const CHECK =
		'the subtest validates its own result: RELEASE_ASSERT in HashSet.cpp aborts the run on a mismatch';
	try {
		const b = new Benchmark();
		await b.init();
		for (let i = 1; i <= ITER; i++) {
			await b.runIteration();
			await f.boundary(`it${String(i).padStart(3, '0')}`, { ops: i });
		}
		await f.done({ ok: true, check: CHECK, metrics: {} });
	} catch (e) {
		console.error(String(e?.stack ?? e));
		await f.done({ ok: false, check: CHECK, metrics: {} });
	}
})();
