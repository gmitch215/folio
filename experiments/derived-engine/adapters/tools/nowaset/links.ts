// lexical symlink check for a hydrated package: every link is relative and resolves inside the package
// directory; links are never followed (usage: node links.ts <pkg-dir>)
import { readdirSync, readlinkSync } from 'node:fs';
import { isAbsolute, join, normalize, resolve, sep } from 'node:path';

const root = resolve(process.argv[2]);
let bad = 0;

function walk(dir: string) {
	for (const e of readdirSync(dir, { withFileTypes: true })) {
		const p = join(dir, e.name);
		if (e.isSymbolicLink()) {
			const t = readlinkSync(p);
			const full = normalize(join(dir, t));
			if (isAbsolute(t) || !(full === root || full.startsWith(root + sep))) {
				console.log(`escaping symlink: ${p} -> ${t}`);
				bad++;
			}
		} else if (e.isDirectory()) {
			walk(p);
		}
	}
}

walk(root);
process.exit(bad ? 1 : 0);
