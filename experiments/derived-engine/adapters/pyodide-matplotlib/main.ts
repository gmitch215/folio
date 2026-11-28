import { runPyAdapter } from '/a/lib/js/pyodide.ts';

await runPyAdapter({
	id: 'pyodide-matplotlib',
	family: 'matplotlib',
	domain: 'graphics',
	packages: ['matplotlib'],
	imports: ['matplotlib'],
	dir: '/a/pyodide-matplotlib',
	notes: 'interpreter family pyodide.asm.wasm (CPython 3.14.2 + matplotlib 3.10.8, numpy, Pillow, kiwisolver, contourpy side modules); Agg rendering to png bytes'
});
