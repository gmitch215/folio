from mako.lookup import TemplateLookup
from mako.template import Template

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'render', 'compile']

LOOKUP = TemplateLookup()
LOOKUP.put_string('base.html', '<html><title><%block name="title">x</%block></title><body>${self.body()}</body></html>')
LOOKUP.put_string('list.html', '''<%inherit file="base.html"/>
<%block name="title">${heading | h}</%block>
<%def name="row(p)"><tr><td>${p["id"]}</td><td>${p["name"].title()}</td><td>${"%.2f" % p["price"]}</td><td>${", ".join(p["tags"]).upper()}</td></tr></%def>
<table>
% for p in rows:
% if p["active"]:
${row(p)}
% else:
<tr class="off"><td>${p["owner"]["first"]} ${p["owner"]["last"].lower() | h}</td></tr>
% endif
% endfor
</table>
<p>${len(rows)} rows, total ${round(sum(p["price"] for p in rows), 2)}</p>
''')


def phase_gen():
	global ROWS, OPS
	ROWS = tree(lcg(3), P['n'])
	OPS += len(ROWS)


def phase_render():
	global OPS
	out = LOOKUP.get_template('list.html').render(heading='Products <1>', rows=ROWS)
	RESULT['list'] = [len(out), H(out)]
	OPS += len(ROWS)


def phase_compile():
	global OPS
	outs = []
	for i in range(P['k']):
		t = Template('% for i in range(n):\n${i}${"!" if i % 3 == 0 else ""},\n% endfor\n${" ".join(sorted(text.split()))} ${x if x is not UNDEFINED else "d"} ' + str(i))
		outs.append(t.render(n=10 + i % 20, text=words(lcg(i + 1), 12), x='v'))
	RESULT['many'] = [len(outs), H('\n'.join(outs))]
	OPS += len(outs)
