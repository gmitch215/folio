var acorn = LIB;
var PHASES = ['gen', 'parse', 'walk', 'tokens'];
var SRC, AST;

function jssrc(r, n) {
	var o = [];
	for (var i = 0; i < n; i++) {
		o.push(
			'// ' +
				words(r, 3) +
				'\nexport async function f' +
				i +
				"(a, b = {}) {\n  const re = /ab+c/gi; let s = `t${a}` + 'x';\n  for (let i = 0; i < " +
				(r() % 50) +
				'; i++) { if (a?.[i] === null) continue; s += b.k ?? i * 2; }\n  class C' +
				i +
				' extends Base { #p = ' +
				(r() % 9) +
				'; static m() { return [...arguments].map((x) => x ** 2); } get v() { return this.#p; } }\n  return new Map([[1, s]]);\n}\n'
		);
	}
	return o.join('\n');
}

function phase_gen() {
	SRC = jssrc(lcg(7), P.n);
	emit('src', SRC.length, H(SRC));
}

function phase_parse() {
	AST = acorn.parse(SRC, {
		ecmaVersion: 'latest',
		sourceType: 'module',
		locations: true,
		ranges: true
	});
	emit('parse', AST.body.length, AST.end);
}

function phase_walk() {
	var counts = {};
	var n = 0;
	(function walk(node) {
		if (!node || typeof node.type !== 'string') return;
		n++;
		counts[node.type] = (counts[node.type] || 0) + 1;
		for (var k in node) {
			if (k === 'loc') continue;
			var v = node[k];
			if (Array.isArray(v)) v.forEach(walk);
			else if (v && typeof v === 'object') walk(v);
		}
	})(AST);
	emit('walk', n, canon(counts));
	emit('last', AST.body[AST.body.length - 1].loc.start.line);
}

function phase_tokens() {
	var n = 0;
	var types = {};
	for (var t of acorn.tokenizer(SRC, { ecmaVersion: 'latest', sourceType: 'module' })) {
		n++;
		types[t.type.label] = (types[t.type.label] || 0) + 1;
	}
	emit('tokens', n, canon(types));
	var errs = 0;
	for (var i = 0; i < 50; i++) {
		try {
			acorn.parse(SRC.slice(0, 200 + i * 7), { ecmaVersion: 'latest', sourceType: 'module' });
		} catch (e) {
			errs++;
		}
	}
	emit('errors', errs);
}
