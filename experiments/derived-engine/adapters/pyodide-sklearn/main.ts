import { runPyAdapter } from '/a/lib/js/pyodide.ts';

await runPyAdapter({
	id: 'pyodide-sklearn',
	family: 'scikit-learn',
	domain: 'scientific',
	packages: ['scikit-learn'],
	imports: ['sklearn'],
	dir: '/a/pyodide-sklearn',
	notes: 'interpreter family pyodide.asm.wasm (CPython 3.14.2 + scikit-learn 1.8.0, scipy and numpy side modules); linear regression, k-means, logistic regression, decision tree, k-nearest neighbours'
});
