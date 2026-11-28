// on paisley-park: one table row per /tmp/a-<id>-<size> output (contract check, pages changed, timing)
import { spawnSync } from 'node:child_process';
import { existsSync, readdirSync, readFileSync } from 'node:fs';
import { join } from 'node:path';

const R = join(process.env.DERIVED_ROOT!, 'adapters');
const dirs = readdirSync('/tmp')
	.filter((n) => /^a-.+-[sml]$/.test(n))
	.sort()
	.map((n) => join('/tmp', n));
for (const d of dirs) {
	const m = join(d, 'manifest.json');
	if (!existsSync(m)) continue;
	const c = spawnSync('node', [join(R, 'tools', 'check_manifest.ts'), d], {
		encoding: 'utf8'
	}).stdout.startsWith('OK');
	const p = spawnSync('node', [join(R, 'lib', 'js', 'pagediff.ts'), d], {
		encoding: 'utf8'
	}).stdout;
	const pages = p.includes('pages_changed=') ? p.split('pages_changed=')[1].split(' ')[0] : '?';
	const j = JSON.parse(readFileSync(m, 'utf8'));
	console.log(
		`${j.adapter.padEnd(26)} ${j.size} check=${c} ok=${j.correctness.ok} pages=${pages} b=${j.boundaries.length} wall=${Math.round(j.metrics.wall_ms / 100) / 10}s rss=${Math.floor(j.metrics.host_rss_peak / 1048576)}MB`
	);
}
