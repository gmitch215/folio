var yaml = LIB;
var PHASES = ['gen', 'dump', 'load', 'docs'];
var ROWS, TEXT;

function phase_gen() {
	ROWS = tree(lcg(3), P.n);
	emit('rows', ROWS.length);
}

function phase_dump() {
	TEXT = yaml.dump(
		{ items: ROWS, meta: { count: ROWS.length, name: 'catalog: "main"' } },
		{ sortKeys: true, lineWidth: -1 }
	);
	emit('dump', TEXT.length, H(TEXT));
}

function phase_load() {
	var back = yaml.load(TEXT);
	emit('load', back.items.length, canon(back.items) === canon(ROWS), H(canon(back)));
}

function phase_docs() {
	var doc =
		'defaults: &d\n  retries: 3\n  tags: [a, b, c]\nprod:\n  <<: *d\n  host: "example.org"\n  multi: |\n    line one\n    line two\n  folded: >\n    one\n    two\nlist:\n  - 1\n  - two\n  - 3.5\n  - null\n  - ~\n  - true\n  - 2001-01-01\n';
	var o = [];
	for (var i = 0; i < P.k; i++) o.push(canon(yaml.load(doc + 'n: ' + i + '\n')));
	emit('many', o.length, H(o.join('\n')));
	var all = yaml.loadAll('---\na: 1\n---\nb: 2\n---\n- x\n- y\n');
	emit('loadAll', canon(all));
}
