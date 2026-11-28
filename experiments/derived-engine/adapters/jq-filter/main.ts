import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { Capture } from '/a/lib/js/capture.ts';
import { lcg, vocab } from '/a/lib/js/gen.ts';

const here = new URL('.', import.meta.url).pathname;
const dist = '/d/jq-filter/pkg/dist';
const cap = await Capture.fromArgs({
	adapter: 'jq-filter',
	family: 'jq',
	domain: 'databases',
	provenance: 'npm',
	modulePath: `${dist}/build/jq.wasm`,
	shipModule: true
});
const wl = JSON.parse(readFileSync(here + 'workload.json', 'utf8'));
const { records } = wl.sizes[cap.meta.size];

const { loadJq } = createRequire(import.meta.url)(`${dist}/index.cjs`);
const jq = await loadJq();
cap.boundary('init');

const rng = lcg(700);
const words = vocab(rng, 64);
const recs = [];
for (let i = 0; i < records; i++) {
	recs.push({
		id: i,
		name: words[rng() % 64] + words[rng() % 64],
		grp: rng() % 16,
		score: rng() % 1000
	});
}
const input = JSON.stringify(recs);
cap.boundary('generate', { ops: records });

let ok = true;
const lines = [];
const runQuery = (q) => {
	const r = jq.raw(input, q, ['-c']);
	if (r.exitCode !== 0) ok = false;
	lines.push(`${q} => ${r.stdout.trimEnd()}`);
};
const half = Math.floor(wl.filters.length / 2);
wl.filters.slice(0, half).forEach(runQuery);
cap.boundary('query_a', { ops: half });
wl.filters.slice(half).forEach(runQuery);
cap.boundary('query_b', { ops: wl.filters.length - half });

const output = lines.join('\n') + '\n';
cap.boundary('done', { ops: wl.filters.length, last: true });

const correctness = cap.compare(
	output,
	here,
	'compact jq output of every filter equals the golden from the system jq binary on paisley-park',
	'txt'
);
correctness.ok = correctness.ok && ok;
cap.finish({
	correctness,
	metrics: { input_bytes: Buffer.byteLength(input), ops: wl.filters.length }
});
