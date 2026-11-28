import { readFileSync } from 'node:fs';
import { Capture } from '/a/lib/js/capture.ts';

const here = new URL('.', import.meta.url).pathname;
const pkg = '/d/treesitter-parse/pkg';
const gram = '/d/treesitter-parse/vscode-grammars/pkg/wasm';
const cap = await Capture.fromArgs({
	adapter: 'treesitter-parse',
	family: 'tree-sitter',
	domain: 'dev-tools',
	provenance: 'npm',
	modulePath: `${pkg}/web-tree-sitter.wasm`,
	notes: 'web-tree-sitter 0.27.2 with the javascript, python and css grammars of @vscode/tree-sitter-wasm 0.3.1'
});
const P = JSON.parse(readFileSync(here + 'params.json', 'utf8'))[cap.meta.size];
const { Parser, Language } = await import(`${pkg}/web-tree-sitter.js`);
await Parser.init({ locateFile: (f) => `${pkg}/${f}` });
const parser = new Parser();
cap.boundary('init');

const langs = {};
for (const l of ['javascript', 'python', 'css'])
	langs[l] = await Language.load(`${gram}/tree-sitter-${l}.wasm`);
const n = P.n;
const src = {
	javascript: Array.from(
		{ length: n },
		(_, i) => `function f${i}(a, b) { return a + b * ${i}; }\n`
	).join(''),
	python: Array.from({ length: n }, (_, i) => `def f${i}(a, b):\n    return a + b * ${i}\n`).join(
		''
	),
	css: Array.from({ length: n }, (_, i) => `.c${i} { color: red; margin: ${i}px; }\n`).join('')
};
cap.boundary('load', { ops: 3 });

const count = (tree, type) => tree.rootNode.descendantsOfType(type).length;
const out = [];
parser.setLanguage(langs.javascript);
let tree = parser.parse(src.javascript);
out.push(
	`js ${count(tree, 'function_declaration')} ${count(tree, 'return_statement')} ${tree.rootNode.hasError}`
);
const add = 'function extra() { return 0; }\n';
tree.edit({
	startIndex: 0,
	oldEndIndex: 0,
	newEndIndex: add.length,
	startPosition: { row: 0, column: 0 },
	oldEndPosition: { row: 0, column: 0 },
	newEndPosition: { row: 1, column: 0 }
});
tree = parser.parse(add + src.javascript, tree);
out.push(
	`js-edit ${count(tree, 'function_declaration')} ${count(tree, 'return_statement')} ${tree.rootNode.hasError}`
);
parser.setLanguage(langs.python);
tree = parser.parse(src.python);
out.push(
	`py ${count(tree, 'function_definition')} ${count(tree, 'return_statement')} ${tree.rootNode.hasError}`
);
parser.setLanguage(langs.css);
tree = parser.parse(src.css);
out.push(`css ${count(tree, 'rule_set')} ${count(tree, 'declaration')} ${tree.rootNode.hasError}`);
cap.boundary('parse', { ops: 6 * n });

tree.delete();
parser.delete();
cap.boundary('done', { ops: 6 * n, last: true });

const correctness = cap.compare(
	out.join('\n'),
	here,
	'node-type counts of parsed generated sources equal the counts the generator implies (python3)',
	'txt'
);
cap.finish({
	correctness,
	metrics: { input_bytes: src.javascript.length + src.python.length + src.css.length, ops: 6 * n }
});
