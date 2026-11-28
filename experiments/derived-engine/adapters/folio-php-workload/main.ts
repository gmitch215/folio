// folio continuation-php workload: the workload run to the end on the PHP 8.5 wasm build with no parks
import { readFileSync } from 'node:fs';
import { pathToFileURL } from 'node:url';
import { Capture } from '/a/lib/js/capture.ts';

const here = new URL('.', import.meta.url).pathname;
const data = '/d/folio-php-workload';
const cap = await Capture.fromArgs({
	adapter: 'folio-php-workload',
	family: 'Folio',
	domain: 'interpreters',
	provenance: 'production',
	modulePath: `${data}/php8.5-worker.mjs.wasm`,
	shipModule: true,
	notes: 'workload.php run on the PHP 8.5.12 embed with the interrupt-park patch and no parks; the golden is the native php 8.5.12 CLI run of the same source'
});
globalThis.location ??= new URL(pathToFileURL(process.cwd() + '/').href);
globalThis.self ??= globalThis;
const L = await import(`${data}/lib.mjs`);
const module = await WebAssembly.compile(readFileSync(cap.meta.modulePath));
const factory = (await import(pathToFileURL(`${data}/php8.5-worker.mjs`).href)).default;
const work = readFileSync(`${data}/workload.php`, 'utf8');

const p = await L.boot(factory, module);
await L.initPhp(p, work);
cap.boundary('init');
L.arm(p, 0);
const res = await L.run(p, work);
const ok = res.ret === 0 && /\d+:\d+:[0-9a-f]{32}:\d+\n$/.test(res.text);
cap.boundary('done', { ops: 0 });

const correctness = cap.compare(
	res.text,
	here,
	'output of the wasm run equals a native php 8.5.12 CLI run of workload.php, byte for byte',
	'txt'
);
correctness.ok = correctness.ok && ok;
cap.finish({ correctness, metrics: { input_bytes: work.length, ops: 0 } });
