var esprima = LIB;
var PHASES = ['gen', 'parse', 'tokenize', 'ranges'];
var SRC, AST;

function jssrc(r, n) {
	var o = [];
	for (var i = 0; i < n; i++) {
		o.push(
			'// ' +
				words(r, 3) +
				'\nfunction f' +
				i +
				'(a, b) {\n  var re = /ab+c/gi, s = "t" + a;\n  for (var i = 0; i < ' +
				(r() % 50) +
				'; i++) { if (a === null) continue; s += b.k || i * 2; }\n  switch (a % 3) { case 0: s++; break; default: s--; }\n  try { throw new Error(s); } catch (e) { return [s, e.message]; } finally { s = 0; }\n}\n'
		);
	}
	return o.join('\n');
}

function phase_gen() {
	SRC = jssrc(lcg(7), P.n);
	emit('src', SRC.length, H(SRC));
}

function phase_parse() {
	AST = esprima.parseScript(SRC, { loc: true, range: true, comment: true });
	emit('parse', AST.body.length, AST.comments.length);
}

function phase_tokenize() {
	var toks = esprima.tokenize(SRC, { range: true });
	var kinds = {};
	toks.forEach(function (t) {
		kinds[t.type] = (kinds[t.type] || 0) + 1;
	});
	emit('tokens', toks.length, canon(kinds));
}

function phase_ranges() {
	var n = 0;
	var counts = {};
	esprima.parseScript(SRC, {}, function (node) {
		n++;
		counts[node.type] = (counts[node.type] || 0) + 1;
	});
	emit('visit', n, canon(counts));
	var errs = 0;
	for (var i = 0; i < 50; i++) {
		try {
			esprima.parseScript(SRC.slice(0, 200 + i * 7));
		} catch (e) {
			errs++;
		}
	}
	emit('errors', errs, AST.body[0].id.name);
}
