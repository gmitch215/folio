import { runPyAdapter } from '/a/lib/js/pyodide.ts';

await runPyAdapter({
	id: 'pyodide-pandas',
	family: 'pandas',
	domain: 'scientific',
	packages: ['pandas'],
	imports: ['pandas'],
	dir: '/a/pyodide-pandas',
	notes: 'interpreter family pyodide.asm.wasm (CPython 3.14.2 + pandas 3.0.2 and numpy side modules); csv ingest, merge, groupby, sort'
});
