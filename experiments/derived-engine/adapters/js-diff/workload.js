var Diff = LIB;
var PHASES = ['gen', 'lines', 'words', 'patch'];
var BASE, VARIANTS;

function phase_gen() {
	var r = lcg(51);
	var base = [];
	for (var i = 0; i < P.n; i++) base.push(sentence(r));
	VARIANTS = [];
	for (var k = 0; k < P.k; k++) {
		var v = base.slice();
		for (var e = 0; e < Math.floor(P.n / 10); e++) {
			var p = r() % v.length;
			switch (r() % 3) {
				case 0:
					v.splice(p, 1);
					break;
				case 1:
					v.splice(p, 0, sentence(r));
					break;
				default:
					v[p] = sentence(r);
			}
		}
		VARIANTS.push(v.join('\n') + '\n');
	}
	BASE = base.join('\n') + '\n';
	emit('gen', BASE.length, VARIANTS.length);
}

function phase_lines() {
	var out = [];
	VARIANTS.forEach(function (v) {
		var parts = Diff.diffLines(BASE, v);
		var add = 0,
			del = 0;
		parts.forEach(function (p) {
			if (p.added) add += p.count;
			else if (p.removed) del += p.count;
		});
		out.push(parts.length + ':' + add + ':' + del);
	});
	emit('lines', out.join(' '));
}

function phase_words() {
	var a = BASE.slice(0, 20000);
	var b = VARIANTS[0].slice(0, 20000);
	var parts = Diff.diffWords(a, b);
	emit('words', parts.length, H(canon(parts)));
	var chars = Diff.diffChars(a.slice(0, 3000), b.slice(0, 3000));
	emit('chars', chars.length, H(canon(chars)));
}

function phase_patch() {
	var patches = VARIANTS.map(function (v) {
		return Diff.createTwoFilesPatch('a', 'b', BASE, v, '', '', { context: 2 });
	});
	emit(
		'patch',
		patches.length,
		patches.reduce(function (n, p) {
			return n + p.length;
		}, 0),
		H(patches.join(''))
	);
	var ok = 0;
	VARIANTS.forEach(function (v, i) {
		if (Diff.applyPatch(BASE, patches[i]) === v) ok++;
	});
	emit('apply', ok);
}
