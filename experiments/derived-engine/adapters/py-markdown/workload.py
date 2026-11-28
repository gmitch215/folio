P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'render', 'extensions']


def phase_gen():
	global DOCS, OPS
	DOCS = [mdoc(lcg(5 + k), P['n']) for k in range(3)]
	OPS += P['n'] * 3


def phase_render():
	global OPS
	for k, d in enumerate(DOCS):
		out = markdown.markdown(d)
		RESULT['html%d' % k] = [len(d), len(out), H(out)]
		OPS += len(d)


def phase_extensions():
	global OPS
	for k, d in enumerate(DOCS):
		md = markdown.Markdown(extensions=['tables', 'fenced_code', 'toc', 'footnotes', 'sane_lists', 'attr_list'])
		out = md.convert(d + '\nfootnote ref[^1]\n\n[^1]: the note\n')
		RESULT['ext%d' % k] = [len(out), H(out), H(md.toc)]
		OPS += len(d)
