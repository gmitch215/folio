// the observable result goes to /out/out/<file>; the engine recomputes its sha256
// and compares it with the golden file pinned in the adapter directory (golden/<size>.sha256)
import { createHash } from 'node:crypto';
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';

export function compareSha256({ out, size, adapterDir, output, check, ext = 'txt' }) {
	mkdirSync(join(out, 'out'), { recursive: true });
	const file = `out/result.${ext}`;
	writeFileSync(join(out, file), output);
	const got = createHash('sha256').update(output).digest('hex');
	const golden = `golden/${size}.sha256`;
	const expected = readFileSync(join(adapterDir, golden), 'utf8').trim();
	return { ok: got === expected, check, compare: 'sha256', output: file, golden, expected, got };
}
