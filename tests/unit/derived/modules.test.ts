import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { readFileSync } from 'node:fs';
import { test } from 'vitest';
import { codecBase64 } from '../../../src/derived/codec-module.ts';
import { decoderBase64 } from '../../../src/derived/decoder-module.ts';

const root = new URL('../../../', import.meta.url);
const sha = (bytes: Uint8Array) => createHash('sha256').update(bytes).digest('hex');
const record = JSON.parse(
	readFileSync(new URL('experiments/derived-engine/wasm/source.json', root), 'utf8')
) as {
	sources: Record<string, string>;
	wasmByCompiler: Record<string, { decoder: string; codec: string }>;
};

test('the embedded modules are the bytes a recorded compiler produced', () => {
	const built = Object.values(record.wasmByCompiler);
	assert.ok(built.length > 0);
	assert.ok(built.some((c) => c.decoder === sha(Buffer.from(decoderBase64, 'base64'))));
	assert.ok(built.some((c) => c.codec === sha(Buffer.from(codecBase64, 'base64'))));
});

test('the recorded source hashes match the sources, so the modules are not stale', () => {
	const file = (path: string) => sha(readFileSync(new URL(path, root)));
	assert.equal(record.sources.wrapper, file('experiments/derived-engine/wasm/derived_codec.c'));
	assert.equal(record.sources.codec, file('experiments/derived-engine/src/core/codec.c'));
	assert.equal(record.sources.engineHeader, file('experiments/derived-engine/src/core/engine.h'));
});

test('the decoder module stays inside the registered size bound', () => {
	assert.ok(Buffer.from(decoderBase64, 'base64').length <= 80 * 1024);
});
