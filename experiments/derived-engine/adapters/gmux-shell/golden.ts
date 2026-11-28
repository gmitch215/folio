// native golden for gmux-shell: dash (the /bin/sh of paisley-park) runs script.sh in a fresh directory
// with stderr merged into stdout, as the guest does; writes golden/s.json
import { spawnSync } from 'node:child_process';
import { mkdirSync, mkdtempSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const work = mkdtempSync(join(tmpdir(), 'gmux-shell-golden-'));
const p = spawnSync('sh', ['-c', 'sh "$1" 2>&1', 'sh', join(here, 'script.sh')], {
	cwd: work,
	encoding: 'utf8'
});
if (p.status !== 0) throw new Error(`script failed: ${p.status}`);
const text = p.stdout;
if (!text.startsWith('BEGIN-OUT\n') || !text.endsWith('FINISH\n'))
	throw new Error(text.slice(-200));
mkdirSync(join(here, 'golden'), { recursive: true });
writeFileSync(join(here, 'golden', 's.json'), JSON.stringify({ result: text }));
process.stdout.write(text);
