import docutils.core

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'html', 'xml']


def rst(r, n):
	o = ['Title %s\n=========\n\n:author: someone\n' % words(r, 2)]
	for i in range(n):
		o.append('Section %d %s\n%s\n\n%s *%s* and **%s** with ``code%d`` and `link <http://example.com/%d>`_ and :emphasis:`x`.\n' % (i, words(r, 2), '-' * 20, paragraph(r, 3), words(r, 2), words(r, 2), i, i))
		o.append('* %s\n* %s\n\n  * %s\n\n1. %s\n2. %s\n' % (sentence(r), sentence(r), words(r, 3), words(r, 3), words(r, 3)))
		o.append('.. note:: %s\n\n::\n\n    literal %d %s\n\n' % (sentence(r), i, words(r, 2)))
		if i % 3 == 0:
			o.append('=====  =====\nname   value\n=====  =====\n%-5s  %-5d\n=====  =====\n' % (words(r, 1)[:5], r() % 99))
		o.append('term %d\n    definition %s\n' % (i, words(r, 3)))
	return '\n'.join(o)


SETTINGS = {'report_level': 5, 'halt_level': 5, 'embed_stylesheet': False, 'stylesheet_path': '', 'output_encoding': 'unicode',
	'input_encoding': 'unicode', 'file_insertion_enabled': False, 'raw_enabled': False, 'datestamp': None, 'generator': False,
	'source_link': False, 'cloak_email_addresses': False}


def phase_gen():
	global DOCS, OPS
	DOCS = [rst(lcg(25 + k), P['n']) for k in range(2)]
	OPS += P['n'] * 2


def phase_html():
	global OPS
	for k, d in enumerate(DOCS):
		out = docutils.core.publish_string(d, writer='html5', settings_overrides=SETTINGS)
		if isinstance(out, bytes):
			out = out.decode('utf-8')
		RESULT['html%d' % k] = [len(d), len(out), H(out)]
		OPS += len(d)


def phase_xml():
	global OPS
	for k, d in enumerate(DOCS):
		out = docutils.core.publish_string(d, writer='pseudoxml', settings_overrides=SETTINGS)
		if isinstance(out, bytes):
			out = out.decode('utf-8')
		RESULT['pxml%d' % k] = [len(out), H(out)]
		out = docutils.core.publish_string(d, writer='xml', settings_overrides=SETTINGS)
		if isinstance(out, bytes):
			out = out.decode('utf-8')
		RESULT['xml%d' % k] = [len(out), H(out)]
		OPS += len(d)
