import pygments
from pygments import highlight
from pygments.formatters import HtmlFormatter, Terminal256Formatter
from pygments.lexers import get_lexer_by_name

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'python', 'javascript', 'json', 'sql', 'tokens']


def pysrc(r, n):
	return '\n'.join('# %s\n@decorator\nclass K%d(Base):\n    def m(self, x, y=None):\n        """doc %d"""\n        return [v * 2 for v in range(%d) if v %% 3 == 0 and x is not None]\n' % (words(r, 3), i, i, r() % 30) for i in range(n))


def jssrc(r, n):
	return '\n'.join('// %s\nexport async function f%d(a, b = {}) {\n  const re = /ab+c/gi; let s = `t${a}` + \'x\';\n  for (let i = 0; i < %d; i++) { if (a?.[i] === null) continue; s += b.k ?? i * 2; }\n  return new Map([[1, s]]);\n}\n' % (words(r, 3), i, r() % 50) for i in range(n))


def sqlsrc(r, n):
	return '\n'.join("SELECT a.id, COUNT(*) AS n, 'x%d' FROM t%d a LEFT JOIN u ON u.id = a.id WHERE a.k > %d -- %s\nGROUP BY a.id ORDER BY n DESC;" % (i, i, r() % 99, words(r, 2)) for i in range(n))


def phase_gen():
	global SRC, OPS
	n = P['n']
	SRC = {'python': pysrc(lcg(1), n), 'javascript': jssrc(lcg(2), n), 'json': json.dumps(tree(lcg(4), n), indent=2), 'sql': sqlsrc(lcg(5), n)}
	OPS += n * 4


def run(lang):
	global OPS
	lx = get_lexer_by_name(lang)
	html = highlight(SRC[lang], lx, HtmlFormatter())
	ansi = highlight(SRC[lang], lx, Terminal256Formatter())
	RESULT[lang] = [len(SRC[lang]), len(html), H(html), len(ansi), H(ansi)]
	OPS += len(SRC[lang])


def phase_python(): run('python')
def phase_javascript(): run('javascript')
def phase_json(): run('json')
def phase_sql(): run('sql')


def phase_tokens():
	global OPS
	counts = {}
	for lang in ('python', 'sql'):
		for tt, v in get_lexer_by_name(lang).get_tokens(SRC[lang]):
			counts[str(tt)] = counts.get(str(tt), 0) + 1
	RESULT['tokens'] = H(sorted(counts.items()))
	OPS += sum(counts.values())
