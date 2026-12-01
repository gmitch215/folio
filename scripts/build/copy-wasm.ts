import { mkdirSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { codecBase64 } from '../../src/derived/codec-module.ts';

export function codecWasm(): Uint8Array {
	return Uint8Array.from(Buffer.from(codecBase64, 'base64'));
}

if (import.meta.main) {
	const out = process.argv[2] ?? join(import.meta.dirname, '..', '..', 'dist', 'derived');
	mkdirSync(out, { recursive: true });
	const bytes = codecWasm();
	writeFileSync(join(out, 'codec.wasm'), bytes);
	console.log(`copied ${bytes.length} bytes to ${join(out, 'codec.wasm')}`);
}
