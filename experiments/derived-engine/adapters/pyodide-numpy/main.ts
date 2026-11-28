import { runPyAdapter } from '/a/lib/js/pyodide.ts';

await runPyAdapter({
	id: 'pyodide-numpy',
	family: 'numpy',
	domain: 'scientific',
	packages: ['numpy'],
	imports: ['numpy'],
	dir: '/a/pyodide-numpy',
	notes: 'interpreter family pyodide.asm.wasm (CPython 3.14.2 + numpy 2.4.6 side modules); matrix product, rfft convolution, linear solve, histogram'
});
