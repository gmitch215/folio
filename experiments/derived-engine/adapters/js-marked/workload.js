var marked = LIB.marked || LIB;
var PHASES = ['gen', 'render', 'lex'];
var DOCS;

function phase_gen() {
	DOCS = [0, 1, 2].map(function (k) {
		return mdoc(lcg(5 + k), P.n);
	});
	emit('docs', DOCS.length, DOCS[0].length);
}

function phase_render() {
	DOCS.forEach(function (d, k) {
		var html = marked.parse(d, { gfm: true, breaks: false });
		emit('html' + k, d.length, html.length, H(html));
	});
	emit(
		'inline',
		H(marked.parseInline('some *text* with `code` and [l](http://x.y) and ~~gone~~'))
	);
}

function phase_lex() {
	var kinds = {};
	var n = 0;
	function walk(tokens) {
		tokens.forEach(function (t) {
			n++;
			kinds[t.type] = (kinds[t.type] || 0) + 1;
			if (t.tokens) walk(t.tokens);
			if (t.items) walk(t.items);
		});
	}
	DOCS.forEach(function (d) {
		walk(marked.lexer(d));
	});
	emit('tokens', n, canon(kinds));
}
