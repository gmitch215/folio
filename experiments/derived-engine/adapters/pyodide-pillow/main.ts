import { runPyAdapter } from '/a/lib/js/pyodide.ts';

await runPyAdapter({
	id: 'pyodide-pillow',
	family: 'pillow',
	domain: 'graphics',
	packages: ['pillow'],
	imports: ['PIL'],
	dir: '/a/pyodide-pillow',
	notes: 'interpreter family pyodide.asm.wasm (CPython 3.14.2 + Pillow 12.2.0 side modules); png decode, nearest and box resize, convert, png/bmp/jpeg encode'
});
