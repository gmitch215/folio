import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { Capture } from '/a/lib/js/capture.ts';

const here = new URL('.', import.meta.url).pathname;
const dist = '/d/rollup-bundle/pkg';
const cap = await Capture.fromArgs({
	adapter: 'rollup-bundle',
	family: 'rollup',
	domain: 'dev-tools',
	provenance: 'npm',
	modulePath: `${dist}/dist/wasm-node/bindings_wasm_bg.wasm`,
	shipModule: true
});
const wl = JSON.parse(readFileSync(here + 'workload.json', 'utf8'));
const { bundles: B, modules: N } = wl.sizes[cap.meta.size];

const { rollup } = createRequire(import.meta.url)(`${dist}/dist/rollup.js`);
cap.boundary('init');

// bundle k is a chain of N virtual modules; the entry prints the last value of the chain
const bundleOne = async (k) => {
	const files = new Map();
	files.set('entry', `import { v } from 'b${k}_m${N - 1}';\nexport const total = v;\n`);
	for (let i = 0; i < N; i++) {
		files.set(
			`b${k}_m${i}`,
			i === 0
				? `export const v = ${k + 7};\n`
				: `import { v as p } from 'b${k}_m${i - 1}';\nexport const v = (p * 31 + ${i} + ${k}) % 1000003;\n`
		);
	}
	const bundle = await rollup({
		input: 'entry',
		logLevel: 'silent',
		onwarn() {},
		plugins: [
			{
				name: 'virtual',
				resolveId: (id) => (files.has(id) ? id : null),
				load: (id) => files.get(id) ?? null
			}
		]
	});
	const { output } = await bundle.generate({ format: 'cjs' });
	await bundle.close();
	const m = { exports: {} };
	new Function('exports', 'module', output[0].code)(m.exports, m);
	return `${k} ${N} ${m.exports.total}`;
};

const lines = [];
const half = Math.floor(B / 2);
for (let k = 0; k < half; k++) lines.push(await bundleOne(k));
cap.boundary('bundle_a', { ops: half });
for (let k = half; k < B; k++) lines.push(await bundleOne(k));
cap.boundary('bundle_b', { ops: B - half });

const output = lines.join('\n') + '\n';
cap.boundary('done', { ops: B, last: true });

const correctness = cap.compare(
	output,
	here,
	'values printed by each bundled and evaluated chain equal the golden from python3 integer recurrence',
	'txt'
);
cap.finish({ correctness, metrics: { input_bytes: B * N * 40, ops: B } });
