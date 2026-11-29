import { importMemory, MemoryPool } from '@gmitch215/folio/memory';

// A guest that is dropped and booted again in one isolate leaves its memory charged until V8 runs a
// full collection. The pool hands that memory to the next boot, so the isolate holds one heap.
// The module below defines a 2-page memory with a 3-byte data segment at offset 16.
const section = (id: number, ...content: number[]) => [id, content.length, ...content];
const source = Uint8Array.from([
	...[0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00],
	...section(5, 1, 0x01, 2, 8),
	...section(7, 1, 6, ...Buffer.from('memory'), 0x02, 0x00),
	...section(11, 1, 0x00, 0x41, 16, 0x0b, 3, 1, 2, 3)
]);

// run importMemory when you build; Workers refuse to compile Wasm at request time
const module = new WebAssembly.Module(importMemory(source));
const pool = new MemoryPool();
const limits = { initial: 2, maximum: 8 };

const first = pool.claim('guest', limits);
const one = new WebAssembly.Instance(module, { env: { memory: first.memory } });
new Uint8Array(first.memory.buffer)[16] = 99;
console.log('first boot reused:', first.reused, 'bytes', first.startBytes);

// the guest is dropped; nothing may run in its memory from here
first.memory.grow(1);
pool.keep('guest', first.memory);
void one;

const second = pool.claim('guest', limits);
const two = new WebAssembly.Instance(module, { env: { memory: second.memory } });
console.log('second boot reused:', second.reused, 'same memory:', second.memory === first.memory);
console.log('start bytes', second.startBytes, 'grown since claim', second.grown());
console.log('data segment rewritten:', [...new Uint8Array(second.memory.buffer, 16, 3)]);
console.log('exports the same memory:', two.exports.memory === second.memory);
