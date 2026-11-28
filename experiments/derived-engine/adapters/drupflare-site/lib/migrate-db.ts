// staging step, run once on the host: the worker's MIGRATE_DB rewrite (site.ts). The host has no
// user-defined collations, so NOCASE_UTF8 in the schema becomes the builtin NOCASE. Writes a new file.
// usage: node migrate-db.ts <source.sqlite> <new-file.sqlite>
import { copyFileSync } from 'node:fs';
import { DatabaseSync } from 'node:sqlite';

const [src, dst] = process.argv.slice(2);
copyFileSync(src, dst);
const db = new DatabaseSync(dst);
db.exec('PRAGMA writable_schema = ON');
const changed = db
	.prepare(
		"UPDATE sqlite_master SET sql = replace(sql, 'NOCASE_UTF8', 'NOCASE') WHERE sql LIKE '%NOCASE_UTF8%'"
	)
	.run().changes;
db.exec('PRAGMA writable_schema = OFF');
const version = Number(db.prepare('PRAGMA schema_version').get().schema_version);
db.exec(`PRAGMA schema_version = ${version + 1}`);
console.log(
	'schema rows rewritten',
	changed,
	'integrity',
	db.prepare('PRAGMA integrity_check').get().integrity_check
);
db.close();
