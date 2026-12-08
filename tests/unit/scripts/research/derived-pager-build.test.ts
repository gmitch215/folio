import { createHash } from 'node:crypto';
import { expect, test } from 'vitest';
import { patchInitialPages } from '../../../../scripts/research/derived-pager-build.ts';
import { binaryen } from '../../../../scripts/research/elastic-walk.ts';

const MAXIMUM = 300;
const sha = (bytes: Uint8Array) => createHash('sha256').update(bytes).digest('hex');

function importedMemory(initial: number): Uint8Array<ArrayBuffer> {
	const module = binaryen.parseText(
		`(module (import "env" "memory" (memory ${initial} ${MAXIMUM})))`
	);
	const bytes = Uint8Array.from(module.emitBinary());
	module.dispose();
	return bytes;
}

// one page less than the minimum must not link; the minimum itself must
function expectMinimum(bytes: Uint8Array<ArrayBuffer>, pages: number) {
	const instantiate = (initial: number) =>
		new WebAssembly.Instance(new WebAssembly.Module(bytes), {
			env: { memory: new WebAssembly.Memory({ initial, maximum: MAXIMUM }) }
		});
	expect(() => instantiate(pages - 1)).toThrow(WebAssembly.LinkError);
	expect(() => instantiate(pages)).not.toThrow();
}

test('keeps a one-byte minimum when the new page count still fits in one byte', () => {
	const { bytes, declared } = patchInitialPages(importedMemory(1), 9);
	expect(declared).toBe(1);
	expect(WebAssembly.validate(bytes)).toBe(true);
	expectMinimum(bytes, 9);
});

test('widens a one-byte minimum that has to grow past one byte', () => {
	const { bytes, declared } = patchInitialPages(importedMemory(1), 200);
	expect(declared).toBe(1);
	expect(WebAssembly.validate(bytes)).toBe(true);
	expectMinimum(bytes, 200);
});

test('writes the same bytes for a two-byte minimum as the patcher always did', () => {
	const { bytes, declared } = patchInitialPages(importedMemory(200), 150);
	expect(declared).toBe(200);
	expect(sha(bytes)).toBe('0a261e53da79834c041085940e70c900e9d03fb8906061022addee8c7d62cdb9');
	expect(WebAssembly.validate(bytes)).toBe(true);
	expectMinimum(bytes, 150);
});

test('refuses a memory past the 1 GiB page table', () => {
	expect(() => patchInitialPages(importedMemory(1), 1 << 14)).toThrow('unexpected memory limits');
});
