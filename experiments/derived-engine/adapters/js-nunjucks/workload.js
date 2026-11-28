var nunjucks = LIB;
var PHASES = ['gen', 'render', 'strings'];
var ROWS, ENV;

function phase_gen() {
	ROWS = tree(lcg(3), P.n);
	var tpls = {
		'base.html':
			'<html><title>{% block title %}x{% endblock %}</title><body>{% block body %}{% endblock %}</body></html>',
		'macros.html':
			'{% macro row(p) %}<tr><td>{{ p.id }}</td><td>{{ p.name | title }}</td><td>{{ p.price }}</td><td>{{ p.tags | join(", ") | upper }}</td></tr>{% endmacro %}',
		'list.html':
			'{% extends "base.html" %}{% import "macros.html" as m %}{% block title %}{{ title }}{% endblock %}' +
			'{% block body %}<table>{% for p in rows %}{% if p.active %}{{ m.row(p) }}{% else %}<tr class="off"><td>{{ p.owner.first }} {{ p.owner.last | lower }}</td></tr>{% endif %}{% else %}<p>none</p>{% endfor %}</table>' +
			'<p>{{ rows | length }} rows</p>{% for g in rows | batch(7) %}<div>{{ loop.index }}:{{ g | length }}:{{ (g | first).name | truncate(3, true, "") }}</div>{% endfor %}{% endblock %}'
	};
	ENV = new nunjucks.Environment(
		{
			getSource: function (name) {
				return tpls[name] ? { src: tpls[name], path: name, noCache: false } : null;
			}
		},
		{ autoescape: true }
	);
	emit('rows', ROWS.length);
}

function phase_render() {
	var out = ENV.render('list.html', { title: 'Products <1>', rows: ROWS });
	emit('list', out.length, H(out));
}

function phase_strings() {
	var o = [];
	for (var i = 0; i < P.k; i++) {
		o.push(
			ENV.renderString(
				'{% for i in range(0, n) %}{{ i }}{% if i % 3 == 0 %}!{% endif %},{% endfor %}{{ text | replace("a", "A") | capitalize }} ' +
					i +
					' {{ x | default("d") }}',
				{ n: 10 + (i % 20), text: words(lcg(i + 1), 12) }
			)
		);
	}
	emit('many', o.length, H(o.join('\n')));
}
