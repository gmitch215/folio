var Mustache = LIB;
var PHASES = ['gen', 'render', 'many'];
var ROWS;

function phase_gen() {
	ROWS = tree(lcg(3), P.n);
	emit('rows', ROWS.length);
}

function phase_render() {
	var partials = {
		row: '<li class="{{#active}}on{{/active}}{{^active}}off{{/active}}">{{id}} {{name}} {{#tags}}[{{.}}]{{/tags}} {{owner.first}} {{{owner.last}}}</li>'
	};
	var out = Mustache.render(
		'<h1>{{title}}</h1><ul>{{#rows}}{{> row}}\n{{/rows}}</ul>{{^rows}}<p>empty</p>{{/rows}}{{! comment }}<p>{{count}} &amp; {{&raw}}</p>',
		{ title: 'A <b> title', rows: ROWS, count: ROWS.length, raw: '<i>x</i>' },
		partials
	);
	emit('list', out.length, H(out));
}

function phase_many() {
	var o = [];
	for (var i = 0; i < P.k; i++) {
		o.push(
			Mustache.render(
				'{{#items}}{{name}}:{{price}};{{/items}}{{#lambda}}text {{x}}{{/lambda}}',
				{
					items: ROWS.slice(i, i + 5),
					x: i,
					lambda: function () {
						return function (text, render) {
							return render(text).toUpperCase();
						};
					}
				}
			)
		);
	}
	emit('many', o.length, H(o.join('\n')));
	Mustache.clearCache();
}
