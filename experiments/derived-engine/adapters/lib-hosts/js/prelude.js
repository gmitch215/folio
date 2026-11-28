// shared by the l11 javascript workloads: output list, fnv1a hash, Park-Miller generator, text generators
var window = undefined;
var OUT = [];
function emit() {
	OUT.push(Array.prototype.slice.call(arguments).join(' '));
}

function H(s) {
	s = String(s);
	var h = 0x811c9dc5;
	for (var i = 0; i < s.length; i++) {
		h ^= s.charCodeAt(i);
		h = Math.imul(h, 16777619) >>> 0;
	}
	return ('00000000' + h.toString(16)).slice(-8);
}

function lcg(seed) {
	var s = seed;
	return function () {
		s = (s * 16807) % 2147483647;
		return s;
	};
}

var WORDS = [
	'alpha',
	'beta',
	'gamma',
	'delta',
	'omega',
	'sigma',
	'kappa',
	'theta',
	'lambda',
	'zeta',
	'river',
	'stone',
	'cloud',
	'forest',
	'ember',
	'harbor',
	'signal',
	'window',
	'garden',
	'bridge',
	'copper',
	'meadow'
];

function words(r, n) {
	var o = [];
	for (var i = 0; i < n; i++) o.push(WORDS[r() % WORDS.length]);
	return o.join(' ');
}

function sentence(r) {
	var s = words(r, 4 + (r() % 9));
	return s[0].toUpperCase() + s.slice(1) + '.!?.'[r() % 4];
}

function paragraph(r, n) {
	var o = [];
	for (var i = 0; i < (n || 4); i++) o.push(sentence(r));
	return o.join(' ');
}

function mdoc(r, n) {
	var o = [];
	for (var i = 0; i < n; i++) {
		o.push('## Section ' + i + ' ' + words(r, 2));
		o.push(
			paragraph(r, 3) +
				' *' +
				words(r, 2) +
				'* and **' +
				words(r, 2) +
				'** with a [link](http://example.com/' +
				words(r, 1) +
				'?id=' +
				i +
				') and `code' +
				i +
				'`.'
		);
		o.push(
			'- ' +
				sentence(r) +
				'\n- ' +
				sentence(r) +
				'\n  - ' +
				words(r, 3) +
				'\n- ' +
				sentence(r)
		);
		o.push('1. ' + words(r, 3) + '\n2. ' + words(r, 3) + '\n3. ' + words(r, 3));
		o.push('> ' + sentence(r));
		o.push('```\nfunction f' + i + '() { return ' + (r() % 100) + '; }\n```');
		if (i % 3 === 0)
			o.push(
				'| a | b | c |\n|---|---|---|\n| ' +
					words(r, 1) +
					' | ' +
					(r() % 100) +
					' | ' +
					words(r, 1) +
					' |'
			);
	}
	return o.join('\n\n') + '\n';
}

function tree(r, n) {
	var rows = [];
	for (var i = 0; i < n; i++) {
		var tags = [];
		var nt = 1 + (r() % 4);
		for (var j = 0; j < nt; j++) tags.push(WORDS[r() % WORDS.length]);
		rows.push({
			id: i,
			name: words(r, 2),
			price: r() % 100000,
			tags: tags,
			owner: { first: words(r, 1), last: words(r, 1), age: 18 + (r() % 60) },
			active: (r() & 1) === 1
		});
	}
	return rows;
}

function canon(v) {
	if (v === null || typeof v !== 'object') return JSON.stringify(v);
	if (Array.isArray(v)) return '[' + v.map(canon).join(',') + ']';
	return (
		'{' +
		Object.keys(v)
			.sort()
			.map(function (k) {
				return JSON.stringify(k) + ':' + canon(v[k]);
			})
			.join(',') +
		'}'
	);
}
