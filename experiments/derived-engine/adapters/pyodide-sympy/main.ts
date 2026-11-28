import { runPyAdapter } from '/a/lib/js/pyodide.ts';

await runPyAdapter({
	id: 'pyodide-sympy',
	family: 'sympy',
	domain: 'scientific',
	packages: ['sympy'],
	imports: ['sympy'],
	dir: '/a/pyodide-sympy',
	notes: 'interpreter family pyodide.asm.wasm (CPython 3.14.2 plus the pure-python sympy 1.14.0 and mpmath wheels); expansion, cyclotomic factoring, exact determinant, integration, linear solve, simplification'
});
