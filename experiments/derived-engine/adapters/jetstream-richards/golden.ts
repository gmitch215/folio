// native oracle: cc builds the workload's own richards.c (no wasm) and runs it for each size's iterations
import { spawnSync } from 'node:child_process';
import { mkdirSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const data = join(process.env.DERIVED_ROOT!, 'adapters-data', 'jetstream-richards');
const exe = join(tmpdir(), 'richards-native');
const build = spawnSync(
	'cc',
	[
		'-O2',
		'-w',
		'-I' + join(here, 'native'),
		'-I' + join(data, 'source'),
		'-o',
		exe,
		join(here, 'golden.c')
	],
	{ stdio: 'inherit' }
);
if (build.status !== 0) throw new Error('cc failed');
mkdirSync(join(here, 'golden'), { recursive: true });
for (const [size, n] of [
	['s', 1],
	['m', 3]
] as [string, number][]) {
	const out = spawnSync(exe, [String(n)], { encoding: 'utf8' });
	if (out.status !== 0) throw new Error(`richards-native failed: ${out.status}`);
	const source = `native cc -O2 build of JetStream richards.c, ${n} iteration(s)`;
	writeFileSync(
		join(here, 'golden', size + '.json'),
		JSON.stringify({ result: out.stdout, source }, null, '\t')
	);
}
