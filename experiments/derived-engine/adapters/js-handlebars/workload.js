var Handlebars = LIB;
var PHASES = ['gen', 'render', 'compile'];
var ROWS;

function phase_gen() {
	ROWS = tree(lcg(3), P.n);
	emit('rows', ROWS.length);
}

function phase_render() {
	var hb = Handlebars.create();
	hb.registerHelper('upper', function (s) {
		return String(s).toUpperCase();
	});
	hb.registerHelper('money', function (n) {
		return (n / 100).toFixed(2);
	});
	hb.registerPartial(
		'row',
		'<li class="{{#if active}}on{{else}}off{{/if}}">{{id}} {{upper name}} {{money price}} {{#each tags}}[{{this}}]{{/each}} {{owner.first}} {{{owner.last}}}</li>'
	);
	var t = hb.compile(
		'<h1>{{title}}</h1><ul>{{#each rows}}{{> row}}\n{{/each}}</ul>{{#unless rows}}<p>empty</p>{{/unless}}<p>{{count}} &amp; {{{raw}}}</p>'
	);
	var out = t({ title: 'A <b> title', rows: ROWS, count: ROWS.length, raw: '<i>x</i>' });
	emit('list', out.length, H(out));
}

function phase_compile() {
	var o = [];
	for (var i = 0; i < P.k; i++) {
		var t = Handlebars.compile(
			'{{#each items}}{{name}}:{{price}};{{/each}}{{#if x}}yes {{x}}{{else}}no{{/if}} ' +
				i +
				' {{lookup items 0}}'
		);
		o.push(
			t({ items: ROWS.slice(i, i + 5), x: i % 2 ? i : 0 }).replace(
				/\[object Object\]/g,
				'obj'
			)
		);
	}
	emit('many', o.length, H(o.join('\n')));
}
