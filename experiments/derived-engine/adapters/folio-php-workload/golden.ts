// native golden: the php 8.5.12 CLI on paisley-park runs workload.php with the same memory limit the
// wasm build sets (lib.mjs initPhp); writes golden/s.json
import { spawnSync } from 'node:child_process';
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const src = readFileSync(
	join(process.env.DERIVED_ROOT!, 'adapters-data', 'folio-php-workload', 'workload.php'),
	'utf8'
);
const p = spawnSync('php', ['-d', 'memory_limit=256M', '-d', 'opcache.enable_cli=0', '-r', src], {
	encoding: 'utf8'
});
if (p.status !== 0) throw new Error(`php failed: ${p.stderr}`);
const text = p.stdout;
const last =
	text
		.split('\n')
		.filter((l) => l !== '')
		.at(-1) ?? '';
if (!text.endsWith('\n') || last.split(':').length - 1 !== 3)
	throw new Error(`unexpected output: ${text.slice(-200)}`);
mkdirSync(join(here, 'golden'), { recursive: true });
writeFileSync(join(here, 'golden', 's.json'), JSON.stringify({ result: text }));
process.stdout.write(text);
