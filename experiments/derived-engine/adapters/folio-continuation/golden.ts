// native golden for folio-continuation: gcc builds tests/c/continuation.c with a driver in a
// pinned image, the cells array is hashed on the host (paisley-park, node golden.ts)
import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { homedir } from 'node:os';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const work = join(homedir(), 'folio-production-build', 'folio-continuation');
mkdirSync(work, { recursive: true });
const img = 'folio-wasi-sdk:34';
const run = spawnSync(
	'docker',
	[
		'run',
		'--rm',
		'--network',
		'none',
		'--memory',
		'2g',
		'--cpus',
		'2',
		'-u',
		`${process.getuid!()}:${process.getgid!()}`,
		'-v',
		join(here, 'native') + ':/src:ro',
		'-v',
		work + ':/w',
		'-w',
		'/w',
		img,
		'sh',
		'-c',
		'gcc -O2 -I/src /src/main.c -o /w/native && /w/native > /w/out.txt'
	],
	{ stdio: 'inherit' }
);
if (run.status !== 0) throw new Error(`docker run failed: ${run.status}`);
const cells = readFileSync(join(work, 'cells.bin'));
if (cells.length !== 4 * 262144) throw new Error(`cells.bin is ${cells.length} bytes`);
const text =
	readFileSync(join(work, 'out.txt'), 'utf8') +
	'cells ' +
	createHash('sha256').update(cells).digest('hex') +
	'\n';
mkdirSync(join(here, 'golden'), { recursive: true });
writeFileSync(join(here, 'golden', 's.json'), JSON.stringify({ result: text }));
process.stdout.write(text);
