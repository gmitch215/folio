P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'html', 'ast']


def phase_gen():
	global DOCS, OPS
	DOCS = [mdoc(lcg(15 + k), P['n']) for k in range(3)]
	OPS += P['n'] * 3


def phase_html():
	global OPS
	md = mistune.create_markdown(plugins=['table', 'strikethrough', 'footnotes', 'task_lists', 'url'])
	for k, d in enumerate(DOCS):
		out = md(d + '\n~~gone~~ and a footnote[^1]\n\n[^1]: note\n')
		RESULT['html%d' % k] = [len(d), len(out), H(out)]
		OPS += len(d)


def count(nodes):
	n = 0
	for t in nodes:
		n += 1
		if 'children' in t and isinstance(t['children'], list):
			n += count(t['children'])
	return n


def phase_ast():
	global OPS
	md = mistune.create_markdown(renderer='ast', plugins=['table'])
	tot = 0
	for d in DOCS:
		tot += count(md(d))
	RESULT['nodes'] = tot
	OPS += tot
