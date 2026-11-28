P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'render', 'compile']

ENV = jinja2.Environment(loader=jinja2.DictLoader({
	'base.html': '<html><title>{% block title %}x{% endblock %}</title><body>{% block body %}{% endblock %}</body></html>',
	'macros.html': '{% macro row(p) %}<tr><td>{{ p.id }}</td><td>{{ p.name|title }}</td><td>{{ "%.2f"|format(p.price) }}</td><td>{{ p.tags|join(", ")|upper }}</td></tr>{% endmacro %}',
	'list.html': '{% extends "base.html" %}{% import "macros.html" as m %}{% block title %}{{ title|e }}{% endblock %}'
		'{% block body %}<table>{% for p in rows %}{% if p.active %}{{ m.row(p) }}{% else %}<tr class="off"><td>{{ p.owner.first }} {{ p.owner.last|lower }}</td></tr>{% endif %}{% else %}<p>none</p>{% endfor %}</table>'
		'<p>{{ rows|length }} rows, total {{ rows|sum(attribute="price")|round(2) }}</p>'
		'{% for g in rows|batch(7) %}<div>{{ loop.index }}:{{ g|length }}:{{ (g|first).name[:3] }}</div>{% endfor %}'
		'{% for k, v in rows|groupby("owner.age") %}{% if loop.first %}<ul>{% endif %}<li>{{ k }}={{ v|length }}</li>{% if loop.last %}</ul>{% endif %}{% endfor %}{% endblock %}',
}), autoescape=True)


def phase_gen():
	global ROWS, OPS
	ROWS = tree(lcg(3), P['n'])
	OPS += len(ROWS)


def phase_render():
	global OPS
	out = ENV.get_template('list.html').render(title='Products <1>', rows=ROWS)
	RESULT['list'] = [len(out), H(out)]
	OPS += len(ROWS)


def phase_compile():
	global OPS
	ENV.filters['split_ws'] = lambda s: s.split()
	outs = []
	for i in range(P['k']):
		t = ENV.from_string('{%% for i in range(n) %%}{{ i }}{%% if i %% 3 == 0 %%}!{%% endif %%},{%% endfor %%}{{ text|split_ws|sort|join("-") }} %d {{ x|default("d") }}' % i)
		outs.append(t.render(n=10 + i % 20, text=words(lcg(i + 1), 12)))
	RESULT['many'] = [len(outs), H('\n'.join(outs))]
	OPS += len(outs)
