import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { test } from 'vitest';
import { codecBase64 } from '../../../../src/derived/codec-module.ts';
import { createPageCodec } from '../../../../src/derived/codec.ts';
import { codecWasm } from '../../../../scripts/build/copy-wasm.ts';

test('the exported codec.wasm holds the embedded bytes and runs as a precompiled module', () => {
	const out = mkdtempSync(join(tmpdir(), 'folio-codec-'));
	try {
		const run = spawnSync(
			process.execPath,
			[join(import.meta.dirname, '../../../../scripts/build/copy-wasm.ts'), out],
			{ encoding: 'utf8' }
		);
		assert.equal(run.status, 0, run.stderr);
		const written = new Uint8Array(readFileSync(join(out, 'codec.wasm')));
		assert.deepEqual(written, new Uint8Array(Buffer.from(codecBase64, 'base64')));
		assert.deepEqual(written, codecWasm());

		const codec = createPageCodec(new WebAssembly.Module(written));
		const page = new Uint8Array(codec.pageBytes).map((_, i) => (i * 7) & 0xff);
		const frame = codec.encode(page);
		const back = new Uint8Array(codec.pageBytes);
		codec.decode(frame, back);
		assert.deepEqual(back, page);
	} finally {
		rmSync(out, { recursive: true, force: true });
	}
});
