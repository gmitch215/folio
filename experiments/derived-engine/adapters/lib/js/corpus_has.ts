// prints which sha256 values (arguments, or sha256sum output on stdin) are corpus binaries
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { DatabaseSync } from 'node:sqlite';

const db = new DatabaseSync(join(process.env.DERIVED_ROOT!, 'state', 'engine.db'), {
	readOnly: true
});
db.exec('PRAGMA busy_timeout = 30000');
const args = process.argv.slice(2);
const shas = args.length
	? args
	: readFileSync(0, 'utf8')
			.split('\n')
			.filter((l) => l.trim())
			.map((l) => l.trim().split(/\s+/)[0]);
const find = db.prepare('select id,domain,q,validation,runnable from binaries where sha256=?');
for (const s of shas) {
	const r = find.get(s) as
		| { id: number; domain: string; q: number; validation: number; runnable: unknown }
		| undefined;
	const msg = r
		? `corpus id=${r.id} domain=${r.domain} q=${r.q} val=${r.validation} runnable=${String(r.runnable)}`
		: 'not in corpus';
	console.log(s.slice(0, 16), msg);
}
db.close();
