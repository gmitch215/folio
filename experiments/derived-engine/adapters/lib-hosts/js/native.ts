// native golden for an l11 javascript adapter: node native.ts <adapter dir> <data dir> [size...]
// evaluates the same script in a fresh v8 context and writes golden/<size>.out and .sha256
import { createHash } from 'node:crypto';
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import vm from 'node:vm';
import { buildScript } from './build.ts';

const [dir, data, ...sizes] = process.argv.slice(2);
const here = dirname(fileURLToPath(import.meta.url));
const app = JSON.parse(readFileSync(`${dir}/app.json`, 'utf8'));
const all = JSON.parse(readFileSync(`${dir}/params.json`, 'utf8'));
mkdirSync(`${dir}/golden`, { recursive: true });
for (const size of sizes.length ? sizes : Object.keys(all)) {
	const script = buildScript({
		lib: `${data}/pkg/${app.lib}`,
		prelude: `${here}/prelude.js`,
		workload: `${dir}/workload.js`,
		params: all[size]
	});
	const ctx = vm.createContext({});
	vm.runInContext(script, ctx);
	for (const p of vm.runInContext('PHASES', ctx)) vm.runInContext(`phase_${p}()`, ctx);
	const out = vm.runInContext("OUT.join('\\n') + '\\n'", ctx);
	const sha = createHash('sha256').update(out).digest('hex');
	writeFileSync(`${dir}/golden/${size}.out`, out);
	writeFileSync(`${dir}/golden/${size}.sha256`, sha + '\n');
	console.log(app.id, size, out.length, sha.slice(0, 12));
}
