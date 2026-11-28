// fetches Pyodide package wheels named in the installed pyodide-lock.json, with dependencies, and
// checks every sha256 against the lock; usage: node pyodide_fetch.ts <dest-dir> <pkg>...
import { createHash } from 'node:crypto';
import { existsSync, mkdirSync, readFileSync, statSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';

const LOCK = join(process.env.DERIVED_ROOT!, 'runtimes', 'pyodide', 'pyodide-lock.json');
const BASE = 'https://cdn.jsdelivr.net/pyodide/v314.0.8/full/';
const [dest, ...want] = process.argv.slice(2);
const lock: Record<string, any> = JSON.parse(readFileSync(LOCK, 'utf8')).packages;
const order: string[] = [];

function add(n: string) {
	n = n.toLowerCase();
	if (order.includes(n)) return;
	for (const d of lock[n].depends) add(d);
	order.push(n);
}

for (const w of want) add(w);
mkdirSync(dest, { recursive: true });
const rec: unknown[] = [];
for (const n of order) {
	const p = lock[n];
	const path = join(dest, p.file_name);
	if (!existsSync(path)) {
		const r = await fetch(BASE + p.file_name, {
			headers: { 'User-Agent': 'wasm-corpus-fetch/1' },
			signal: AbortSignal.timeout(300_000)
		});
		if (!r.ok) throw new Error(`GET ${p.file_name}: ${r.status}`);
		const data = Buffer.from(await r.arrayBuffer());
		if (createHash('sha256').update(data).digest('hex') !== p.sha256)
			throw new Error('sha256 mismatch for ' + n);
		writeFileSync(path, data);
	}
	const size = statSync(path).size;
	rec.push({
		name: n,
		version: p.version,
		file: p.file_name,
		url: BASE + p.file_name,
		bytes: size,
		sha256: p.sha256
	});
	console.log(n, p.version, size);
}
writeFileSync(join(dest, 'wheels.json'), JSON.stringify(rec, null, 1));
