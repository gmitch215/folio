var showdown = LIB;
var PHASES = ['gen', 'render', 'options'];
var DOCS;

function phase_gen() {
	DOCS = [0, 1, 2].map(function (k) {
		return mdoc(lcg(9 + k), P.n).replace(/```\n([^`]*)\n```/g, function (m, c) {
			return c
				.split('\n')
				.map(function (l) {
					return '    ' + l;
				})
				.join('\n');
		});
	});
	emit('docs', DOCS.length, DOCS[0].length);
}

function phase_render() {
	var c = new showdown.Converter();
	DOCS.forEach(function (d, k) {
		var html = c.makeHtml(d);
		emit('html' + k, d.length, html.length, H(html));
	});
}

function phase_options() {
	var c = new showdown.Converter({
		tables: true,
		strikethrough: true,
		tasklists: true,
		simplifiedAutoLink: true,
		ghCodeBlocks: true,
		headerLevelStart: 2
	});
	DOCS.forEach(function (d, k) {
		var html = c.makeHtml(d + '\n~~gone~~ http://example.org/x\n\n- [x] done\n- [ ] todo\n');
		emit('gfm' + k, html.length, H(html));
	});
}
