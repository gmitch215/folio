#!/usr/bin/env node
// V8 code-size probe. Compiles one module (never instantiates) and prints one JSON line.
// Run: node --expose-gc <mode flags> codegen.ts <file.wasm>

import { readFileSync } from 'node:fs';
import v8 from 'node:v8';

const file = process.argv[2];
const bytes = readFileSync(file);
const settle = (): void => {
	(globalThis as any).gc();
	(globalThis as any).gc();
};

settle();
const rss0 = process.memoryUsage().rss;
const heap0 = v8.getHeapCodeStatistics();
const t0 = performance.now();
(globalThis as any).kept = new WebAssembly.Module(bytes);
const compileMs = performance.now() - t0;
settle();
const rss1 = process.memoryUsage().rss;
const heap1 = v8.getHeapCodeStatistics();

const mib = (n: number): number => +(n / 2 ** 20).toFixed(3);
console.log(
	JSON.stringify({
		binary: file.split('/').pop(),
		module_bytes: bytes.length,
		exports: WebAssembly.Module.exports((globalThis as any).kept).length,
		compile_ms: +compileMs.toFixed(2),
		rss_delta_mib: mib(rss1 - rss0),
		rss_note: 'upper bound: rss after two gc minus rss before compile',
		rss_delta_bytes_per_module_byte: +((rss1 - rss0) / bytes.length).toFixed(2),
		code_and_metadata_delta_mib: mib(
			heap1.code_and_metadata_size - heap0.code_and_metadata_size
		),
		bytecode_and_metadata_delta_mib: mib(
			heap1.bytecode_and_metadata_size - heap0.bytecode_and_metadata_size
		),
		node: process.version
	})
);
