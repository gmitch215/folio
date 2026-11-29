import assert from 'node:assert/strict';
import { test } from 'vitest';
import { importMemory } from '../../../src/memory/import-memory.ts';
import { memoryImports } from '../../../src/memory/imports.ts';

const PAGE = 65536;
const header = [0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00];
const name = (value: string) => [value.length, ...Buffer.from(value)];
const section = (id: number, ...content: number[]) => [id, content.length, ...content];
const memorySection = (...limits: number[]) => section(5, 1, ...limits);
const exportMemory = section(7, 1, ...name('memory'), 0x02, 0x00);
const bytesOf = (...parts: number[][]) => Uint8Array.from([...header, ...parts.flat()]);

// an empty function, so a function section and a code section follow the memory
const withFunction = (...memory: number[][]) =>
	bytesOf(
		section(1, 1, 0x60, 0, 0),
		section(3, 1, 0),
		...memory,
		exportMemory,
		section(10, 1, 2, 0, 0x0b)
	);

test('a defined memory becomes an env.memory import with the same limits', () => {
	const out = importMemory(bytesOf(memorySection(0x01, 2, 8), exportMemory));
	assert.ok(WebAssembly.validate(out));
	assert.deepEqual(memoryImports(out), [
		{ module: 'env', name: 'memory', initial: 2, maximum: 8, shared: false, memory64: false }
	]);
	assert.deepEqual(
		WebAssembly.Module.imports(new WebAssembly.Module(out)).map((entry) => entry.kind),
		['memory']
	);
});

test('the instance uses the memory the host passes and re-exports that object', () => {
	const out = importMemory(bytesOf(memorySection(0x00, 1), exportMemory));
	const memory = new WebAssembly.Memory({ initial: 3 });
	const instance = new WebAssembly.Instance(new WebAssembly.Module(out), { env: { memory } });
	assert.equal(instance.exports.memory, memory);
	assert.equal(memory.buffer.byteLength, 3 * PAGE);
});

test('a passed memory below the declared minimum is a LinkError', () => {
	const out = importMemory(bytesOf(memorySection(0x00, 2), exportMemory));
	const memory = new WebAssembly.Memory({ initial: 1 });
	assert.throws(
		() => new WebAssembly.Instance(new WebAssembly.Module(out), { env: { memory } }),
		WebAssembly.LinkError
	);
});

test('a shared memory stays shared and needs a shared memory', () => {
	const out = importMemory(bytesOf(memorySection(0x03, 1, 4), exportMemory));
	assert.deepEqual(memoryImports(out), [
		{ module: 'env', name: 'memory', initial: 1, maximum: 4, shared: true, memory64: false }
	]);
	const shared = new WebAssembly.Memory({ initial: 1, maximum: 4, shared: true });
	const instance = new WebAssembly.Instance(new WebAssembly.Module(out), {
		env: { memory: shared }
	});
	assert.equal(instance.exports.memory, shared);
	assert.throws(
		() =>
			new WebAssembly.Instance(new WebAssembly.Module(out), {
				env: { memory: new WebAssembly.Memory({ initial: 1, maximum: 4 }) }
			}),
		WebAssembly.LinkError
	);
});

test('the import section is created before the function section and the module validates', () => {
	const input = withFunction(memorySection(0x00, 1));
	const out = importMemory(input);
	assert.ok(WebAssembly.validate(input));
	assert.ok(WebAssembly.validate(out));
	const ids: number[] = [];
	let at = 8;
	while (at < out.length) {
		ids.push(out[at]!);
		at += 2 + out[at + 1]!;
	}
	assert.deepEqual(ids, [1, 2, 3, 7, 10]);
});

test('an existing import section gains the memory after its other imports', () => {
	const input = bytesOf(
		section(1, 1, 0x60, 0, 0),
		section(2, 1, ...name('env'), ...name('tick'), 0x00, 0x00),
		memorySection(0x00, 1),
		exportMemory
	);
	const out = importMemory(input);
	assert.ok(WebAssembly.validate(out));
	const module = new WebAssembly.Module(out);
	assert.deepEqual(
		WebAssembly.Module.imports(module).map((entry) => `${entry.name}:${entry.kind}`),
		['tick:function', 'memory:memory']
	);
	const memory = new WebAssembly.Memory({ initial: 1 });
	const instance = new WebAssembly.Instance(module, { env: { tick() {}, memory } });
	assert.equal(instance.exports.memory, memory);
});

test('active data segments land in the passed memory', () => {
	const input = bytesOf(
		memorySection(0x00, 1),
		exportMemory,
		section(11, 1, 0x00, 0x41, 0x08, 0x0b, 3, 7, 8, 9)
	);
	const memory = new WebAssembly.Memory({ initial: 1 });
	new WebAssembly.Instance(new WebAssembly.Module(importMemory(input)), { env: { memory } });
	assert.deepEqual([...new Uint8Array(memory.buffer, 8, 3)], [7, 8, 9]);
});

test('custom module and field names, and custom sections stay where they were', () => {
	const custom = section(0, ...name('note'), 1, 2, 3);
	const input = bytesOf(custom, memorySection(0x00, 1), exportMemory, custom);
	const out = importMemory(input, { module: 'host', name: 'heap' });
	assert.ok(WebAssembly.validate(out));
	assert.deepEqual(memoryImports(out), [
		{
			module: 'host',
			name: 'heap',
			initial: 1,
			maximum: undefined,
			shared: false,
			memory64: false
		}
	]);
	assert.equal(WebAssembly.Module.customSections(new WebAssembly.Module(out), 'note').length, 2);
});

test('a module that already imports its memory comes back as a copy', () => {
	const imported = importMemory(bytesOf(memorySection(0x00, 1), exportMemory));
	const again = importMemory(imported);
	assert.deepEqual(again, imported);
	assert.notEqual(again, imported);
});

test('the input bytes are left alone', () => {
	const input = bytesOf(memorySection(0x00, 1), exportMemory);
	const before = Uint8Array.from(input);
	importMemory(input);
	assert.deepEqual(input, before);
});

test('refuses a module with no memory, several memories or other bytes', () => {
	assert.throws(() => importMemory(bytesOf()), TypeError);
	assert.throws(() => importMemory(bytesOf(section(5, 2, 0x00, 1, 0x00, 1))), TypeError);
	assert.throws(() => importMemory(Uint8Array.from([1, 2, 3])), TypeError);
	assert.throws(() => importMemory(Uint8Array.from([...header, 5, 9, 1])), RangeError);
});
