// on paisley-park: node verify_adapter.ts [--fix] <id>...; adapter.json module sha256 equals the file under
// adapters-data (or the adapter dir); --fix writes the computed sha256 into adapter.json
import { createHash } from 'node:crypto';
import { existsSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';

const R = process.env.DERIVED_ROOT!;
let args = process.argv.slice(2);
const fix = args[0] === '--fix';
if (fix) args = args.slice(1);
let bad = 0;
for (const i of args) {
	const f = `${R}/adapters/${i}/adapter.json`;
	const a = JSON.parse(readFileSync(f, 'utf8'));
	const m = a.module;
	let p: string;
	if (m.path.startsWith('/opt/folio/')) p = R + '/runtimes/' + m.path.slice('/opt/folio/'.length);
	else {
		p = join(R, 'adapters-data', i, m.path);
		if (!existsSync(p)) p = join(R, 'adapters', i, m.path);
	}
	const h = createHash('sha256').update(readFileSync(p)).digest('hex');
	if (fix && h !== m.sha256) {
		m.sha256 = h;
		writeFileSync(f, JSON.stringify(a, null, '\t') + '\n');
	}
	const ok = (h === m.sha256 || fix) && a.id === i;
	if (!ok) bad++;
	console.log(ok ? 'OK  ' : 'BAD ', i, ok ? '' : h);
}
process.exitCode = bad ? 1 : 0;
