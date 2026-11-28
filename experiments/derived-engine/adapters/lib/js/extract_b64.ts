// writes every embedded base64 wasm module of a bundled js file as <out-dir>/<name>.wasm (text
// parsing only, nothing is run); usage: node extract_b64.ts <file.js> <out-dir>
import { createHash } from 'node:crypto';
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';

const [src, outDir] = process.argv.slice(2);
const text = readFileSync(src, 'utf8');
mkdirSync(outDir, { recursive: true });
const re = /var name\$?\w*\s*=\s*"(\w+)";\s*var data\$?\w*\s*=\s*"(AGFzbQ[A-Za-z0-9+/=]+)"/g;
for (const m of text.matchAll(re)) {
	const b = Buffer.from(m[2], 'base64');
	writeFileSync(join(outDir, m[1] + '.wasm'), b);
	console.log(m[1], b.length, createHash('sha256').update(b).digest('hex'));
}
