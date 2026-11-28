from markdown_it import MarkdownIt

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'render', 'tokens']


def phase_gen():
	global DOCS, OPS
	DOCS = [mdoc(lcg(95 + k), P['n']) for k in range(3)]
	OPS += P['n'] * 3


def phase_render():
	global OPS
	md = MarkdownIt('commonmark').enable('table').enable('strikethrough')
	for k, d in enumerate(DOCS):
		out = md.render(d + '\n~~gone~~ text\n')
		RESULT['html%d' % k] = [len(d), len(out), H(out)]
		OPS += len(d)
	z = MarkdownIt('zero').enable(['emphasis', 'link'])
	RESULT['zero'] = H(z.render(DOCS[0]))


def phase_tokens():
	global OPS
	md = MarkdownIt('gfm-like') if False else MarkdownIt('commonmark').enable('table')
	n = 0
	kinds = {}
	for d in DOCS:
		for t in md.parse(d):
			n += 1
			kinds[t.type] = kinds.get(t.type, 0) + 1
			for c in t.children or []:
				n += 1
				kinds[c.type] = kinds.get(c.type, 0) + 1
	RESULT['tokens'] = [n, sorted(kinds.items())]
	OPS += n
