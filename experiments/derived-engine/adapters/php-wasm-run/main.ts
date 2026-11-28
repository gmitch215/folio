import { readFileSync, readdirSync } from 'node:fs';
import { Capture } from '/a/lib/js/capture.ts';

const here = new URL('.', import.meta.url).pathname;
const root = '/d/php-wasm-run/node_modules/@php-wasm';
const mode = typeof WebAssembly.Suspending === 'function' ? 'jspi' : 'asyncify';
const cap = await Capture.fromArgs({
	adapter: 'php-wasm-run',
	family: 'php',
	domain: 'runtimes',
	provenance: 'npm',
	modulePath: `${root}/node-8-4/${mode}/8_4_27/php_8_4.wasm`,
	shipModule: true,
	notes: `@php-wasm/node 3.1.66 PHP 8.4.27 ${mode} build run through @php-wasm/universal`
});
const P = JSON.parse(readFileSync(here + 'params.json', 'utf8'))[cap.meta.size];
const { loadNodeRuntime } = await import(`${root}/node/index.js`);
const { PHP } = await import(`${root}/universal/index.js`);
const php = new PHP(await loadNodeRuntime('8.4', { emscriptenOptions: { processId: 1 } }));
cap.boundary('init');
const scripts = readdirSync(here + 'scripts')
	.sort()
	.map((f) => [
		f,
		readFileSync(`${here}scripts/${f}`, 'utf8').replace(/%N%/g, P.N).replace(/%K%/g, P.K)
	]);
cap.boundary('load', { ops: scripts.length });

const out = [];
let ops = 0;
for (const [name, code] of scripts) {
	const r = await php.run({
		code: code.replace('<?php', "<?php ini_set('memory_limit', '2G');")
	});
	if (r.errors) throw new Error(`${name}: ${r.errors}`);
	out.push(r.text.trimEnd());
	ops++;
	if (ops === 3) cap.boundary('compute', { ops });
}
php.exit?.();
cap.boundary('done', { ops, last: true });

const correctness = cap.compare(
	out.join('\n'),
	here,
	'script outputs equal native php 8.5 running the same scripts'
);
cap.finish({ correctness, metrics: { input_bytes: P.N * 8, ops } });
