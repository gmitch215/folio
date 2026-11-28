// l11 lua host: one pure-lua library under wasmoon (Lua 5.4 in glue.wasm), sources mounted into the glue's own
// file system; the output text is compared with the golden from native lua 5.4.7
// usage: node app.ts <adapter dir> --size <s|m> --out <dir>
import { readFileSync, readdirSync, statSync } from 'node:fs';
import { createRequire } from 'node:module';
import { Capture } from '/a/lib/js/capture.ts';

const dir = process.argv[2];
const app = JSON.parse(readFileSync(`${dir}/app.json`, 'utf8'));
const dist = '/d/wasmoon-lua/pkg/dist';
const cap = await Capture.fromArgs({
	adapter: app.id,
	family: app.family,
	domain: app.domain,
	provenance: 'npm',
	modulePath: `${dist}/glue.wasm`,
	shipModule: true,
	notes: app.notes,
	v2: true,
	moduleId: 'wasmoon',
	role: 'runtime',
	identity: {
		runtime_family: 'lua',
		library_family: app.family,
		application_family: app.family,
		workload: app.id
	}
});
const { LuaFactory } = createRequire(import.meta.url)(`${dist}/index.js`);
const factory = new LuaFactory();
const lua = await factory.createEngine();
cap.boundary('init');

const skip = /^(\.git|spec|test|tests|docs|doc|examples|example|bench|benchmarks|rockspecs|util)$/;
const walk = async (host, guest) => {
	for (const f of readdirSync(host).sort()) {
		const p = `${host}/${f}`;
		if (statSync(p).isDirectory()) {
			if (!skip.test(f)) await walk(p, `${guest}/${f}`);
		} else if (f.endsWith('.lua')) await factory.mountFile(`${guest}/${f}`, readFileSync(p));
	}
};
await walk(`/d/${app.id}/src`, '/src');
await factory.mountFile('/l11/common.lua', readFileSync('/a/lib-hosts/lua/common.lua'));
await factory.mountFile('/l11/workload.lua', readFileSync(`${dir}/workload.lua`));
await factory.mountFile('/l11/params.lua', readFileSync(`${dir}/params.lua`));
await lua.doString(`dofile('/l11/common.lua')
local cfg = dofile('/l11/params.lua')
package.path = cfg.path .. ';' .. package.path
P = cfg['${cap.meta.size}']
dofile('/l11/workload.lua')`);
cap.boundary('load');

const list = (await lua.doString("return table.concat(PHASES, ',')")).split(',');
const n = Number(await lua.doString('return P.n'));
for (const p of list) {
	await lua.doString(`phase_${p}()`);
	cap.boundary(p, { ops: n });
}
cap.boundary('done', { ops: n, last: true });
const output = await lua.doString("return table.concat(OUT, '\\n') .. '\\n'");
const correctness = cap.compare(
	output,
	dir,
	`output text equals the golden computed by native lua 5.4.7 with the same pinned ${app.package} commit`,
	'txt'
);
const inputBytes = Number(await lua.doString('return P.input_bytes or 0'));
lua.global.close?.();
cap.finish({ correctness, metrics: { input_bytes: inputBytes, ops: n } });
