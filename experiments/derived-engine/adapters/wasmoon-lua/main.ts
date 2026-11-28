import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { Capture } from '/a/lib/js/capture.ts';

const here = new URL('.', import.meta.url).pathname;
const dist = '/d/wasmoon-lua/pkg/dist';
const cap = await Capture.fromArgs({
	adapter: 'wasmoon-lua',
	family: 'wasmoon',
	domain: 'runtimes',
	provenance: 'npm',
	modulePath: `${dist}/glue.wasm`,
	shipModule: true
});
const wl = JSON.parse(readFileSync(here + 'workload.json', 'utf8'));
const { items: N } = wl.sizes[cap.meta.size];

const { LuaFactory } = createRequire(import.meta.url)(`${dist}/index.js`);
const factory = new LuaFactory();
const lua = await factory.createEngine();
cap.boundary('init');

// Lua 5.4 integer arithmetic; every intermediate stays below 2^53 so the python golden matches
await lua.doString(`
	T = {}
	for i = 1, ${N} do T[i] = (i * 1103515245 + 12345) % 2147483648 end
`);
cap.boundary('load', { ops: N });

await lua.doString('table.sort(T)');
cap.boundary('sort', { ops: N });

await lua.doString(`
	S = 0
	for i = 1, ${N} do S = (S * 31 + T[i]) % 1000000007 end
	local parts = {}
	for i = 1, 50 do parts[#parts + 1] = string.format('%d', T[i * (${N} // 50)]) end
	R = table.concat(parts, ',')
	local str = string.rep('abc', ${N} // 10)
	local _, c = str:gsub('b', 'x')
	G = c
`);
cap.boundary('fold', { ops: N });

const S = lua.global.get('S');
const G = lua.global.get('G');
const R = lua.global.get('R');
const output = `${S} ${G} ${R}\n`;
cap.boundary('done', { ops: N, last: true });

const correctness = cap.compare(
	output,
	here,
	'sorted fold, sampled values and gsub count from Lua equal the golden from python3',
	'txt'
);
lua.global.close?.();
cap.finish({ correctness, metrics: { input_bytes: N * 8, ops: N } });
