// builds nowaset candidates.json from node-wasm-set.json and picks the pilot; run on paisley-park
// usage: node candidates.ts <node-wasm-set.json> <out.json> [pilot-count]
import { readFileSync, writeFileSync } from 'node:fs';

const DOMAINS: [string, RegExp][] = [
	['compression', /zlib|brotli|zstd|gzip|compress|decompress|lz4|snappy|inflate|deflate/],
	['crypto', /crypt|hash|digest|sha|aes|cipher|sign|hmac|argon|scrypt|random|uuid|jwt/],
	['image', /image|png|jpeg|jpg|gif|svg|webp|raster|canvas|render|font|pdf|graphic|photo/],
	['audio-video', /audio|video|codec|mp3|mp4|ffmpeg|wav|sound|media|opus|h264/],
	['database', /sql|database|db|sqlite|query|index|storage|key-?value|orm/],
	['parsing', /parse|parser|tree-sitter|grammar|lexer|ast|markdown|yaml|xml|json|csv|toml|regex/],
	[
		'compiler-tools',
		/compiler|compile|assembl|wasm|webassembly|wat|interpreter|transpil|bundl|lint|minif|babel|swc|esbuild/
	],
	['math-numeric', /math|numeric|matrix|linear|solver|fft|stat|geometry|bigint|decimal|simd/],
	['ml-ai', /ml|machine|tensor|onnx|neural|embedding|token|llm|model/],
	['games-graphics', /game|physics|engine|3d|shader|emulat|chess/],
	['networking', /http|net|socket|dns|tls|ssh|proxy|fetch|websocket/],
	['text-i18n', /text|unicode|string|locale|font|diff|encoding|utf|tokeniz/]
];

const nz = (x: unknown) => (x === undefined ? null : x);

function guessDomain(name: string, meta: any): string {
	const text = [name, meta.description || '', (meta.topics || []).join(' ')]
		.join(' ')
		.toLowerCase();
	for (const [dom, pat] of DOMAINS) {
		if (pat.test(text)) return dom;
	}
	return 'other';
}

function testsOk(tests: Record<string, any>): boolean {
	return Object.values(tests).some(
		(t) => (t.num_passing ?? 0) > 0 && (t.num_failing ?? 0) === 0 && !t.timed_out
	);
}

const reverse = (s: string) => [...s].reverse().join('');

// python max() key: (domain new, module new, toolchain new, smallest repo, package name reversed)
function better(a: any, b: any, doms: Set<string>, mods: Set<string>, tools: Set<string>): boolean {
	const key = (r: any) => [
		!doms.has(r.domain_guess),
		!mods.has(r.modules[0].sha256),
		!tools.has(r.install || ''),
		-(r.size_kb || 0),
		reverse(r.package)
	];
	const ka = key(a);
	const kb = key(b);
	for (let i = 0; i < ka.length; i++) {
		if (ka[i] === kb[i]) continue;
		return ka[i] > kb[i];
	}
	return false;
}

function pick(rows: any[], want: number): any[] {
	const pool = rows.filter(
		(r) => r.modules.length && r.tests_ok && r.commit && (r.size_kb || 0) <= 20000
	);
	const chosen: any[] = [];
	const doms = new Set<string>();
	const mods = new Set<string>();
	const tools = new Set<string>();
	while (chosen.length < want && pool.length) {
		// greedy: a new domain, a new module, a new toolchain, then the smallest repo
		let best = pool[0];
		for (const r of pool) {
			if (better(r, best, doms, mods, tools)) best = r;
		}
		chosen.push(best);
		doms.add(best.domain_guess);
		mods.add(best.modules[0].sha256);
		tools.add(best.install || '');
		pool.splice(pool.indexOf(best), 1);
	}
	return chosen;
}

function main() {
	const [src, out] = process.argv.slice(2, 4);
	const want = process.argv.length > 4 ? Number(process.argv[4]) : 20;
	const d = JSON.parse(readFileSync(src, 'utf8'));
	const rows: any[] = [];
	for (const name of Object.keys(d).sort()) {
		const v = d[name];
		const gm = v.github_metadata;
		const s = v.scripts;
		const tests: Record<string, any> = s.tests || {};
		const mods: Record<string, any> = v.wasm_module_details || {};
		const onlyKeys = (t: any, keys: string[]) =>
			Object.fromEntries(Object.entries(t).filter(([kk]) => keys.includes(kk)));
		rows.push({
			package: name,
			commit: nz(gm.commit_SHA),
			size_kb: nz(gm.size),
			stars: nz(gm.stargazers_count),
			license: gm.license && typeof gm.license === 'object' ? nz(gm.license.spdx_id) : null,
			domain_guess: guessDomain(name, gm),
			install: nz(s.install),
			build: nz(s.build),
			tests: Object.fromEntries(
				Object.entries(tests).map(([k, t]) => [
					k,
					onlyKeys(t, [
						'script',
						'num_passing',
						'num_failing',
						'timed_out',
						'test_infras'
					])
				])
			),
			tests_ok: testsOk(tests),
			modules: Object.keys(mods)
				.sort()
				.map((h) => ({
					sha256: h,
					size_bytes: nz(mods[h].size_bytes),
					dump_path: nz(mods[h].dump_path),
					static_paths: nz(mods[h].static_paths)
				})),
			files_with_wasm: (v.wasm_dependencies || {}).files_with_wasm ?? [],
			wasm_in_dependencies: (v.wasm_dependencies || {}).wasm_in_dependencies ?? []
		});
	}
	writeFileSync(
		out,
		JSON.stringify(
			{
				source: 'NodeWasmStudy dataset/node-wasm-set.json',
				count: rows.length,
				packages: rows
			},
			null,
			'\t'
		)
	);
	console.log('wrote', out, rows.length);
	const pilot = pick(rows, want);
	console.log(
		JSON.stringify(
			pilot.map((p) => [
				p.package,
				p.domain_guess,
				p.install,
				p.size_kb,
				p.modules[0].sha256.slice(0, 12)
			])
		)
	);
}

main();
