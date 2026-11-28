import { runPyAdapter } from '/a/lib/js/pyodide.ts';

await runPyAdapter({
	id: 'pyodide-scipy',
	family: 'scipy',
	domain: 'scientific',
	packages: ['scipy'],
	imports: ['numpy'],
	dir: '/a/pyodide-scipy',
	notes: 'interpreter family pyodide.asm.wasm (CPython 3.14.2 + scipy 1.18.0 and numpy side modules); sparse matvec, fft convolution, lu solve, exact special functions, quad, linprog'
});
