// writes golden/<size>.sha256 beside every golden/<size>.json of the named adapters: the sha256 of
// the golden result text ("result") or the stored digest ("sha256"); run on paisley-park after golden.ts
import { createHash } from 'node:crypto';
import { readdirSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';

const root = join(process.env.DERIVED_ROOT!, 'adapters');
for (const id of process.argv.slice(2)) {
	const g = join(root, id, 'golden');
	for (const f of readdirSync(g).sort()) {
		if (!f.endsWith('.json')) continue;
		const d = JSON.parse(readFileSync(join(g, f), 'utf8'));
		const h = 'sha256' in d ? d.sha256 : createHash('sha256').update(d.result).digest('hex');
		writeFileSync(join(g, f.slice(0, -5) + '.sha256'), h + '\n');
	}
}
