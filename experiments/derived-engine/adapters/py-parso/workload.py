import parso

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'parse', 'walk', 'errors']


def pysrc(r, n):
	o = ['import os, sys', 'from typing import List']
	for i in range(n):
		o.append('class K%d(Base):\n    """doc %d"""\n    x: int = %d\n\n    def m(self, a, b=None, *args, **kw):\n        # %s\n        return [v * 2 for v in range(%d) if v %% 3 == 0 and a is not None] + (args or [])\n\n    async def g(self):\n        async with self.lock as l:\n            await l.run(f"{self.x}-%d")\n' % (i, i, r() % 100, words(r, 3), r() % 30, i))
	return '\n'.join(o)


def phase_gen():
	global SRC, OPS
	SRC = pysrc(lcg(81), P['n'])
	OPS += P['n']


def phase_parse():
	global TREE, OPS
	g = parso.load_grammar(version='3.12')
	TREE = g.parse(SRC)
	RESULT['roundtrip'] = TREE.get_code() == SRC
	RESULT['children'] = len(TREE.children)
	OPS += len(SRC)


def phase_walk():
	global OPS
	counts = {}
	n = 0
	stack = [TREE]
	while stack:
		x = stack.pop()
		n += 1
		counts[x.type] = counts.get(x.type, 0) + 1
		stack.extend(getattr(x, 'children', []))
	RESULT['nodes'] = [n, sorted(counts.items())]
	RESULT['classes'] = [c.name.value for c in TREE.iter_classdefs()][:3]
	RESULT['funcs'] = len(list(TREE.iter_funcdefs())) + sum(len(list(c.iter_funcdefs())) for c in TREE.iter_classdefs())
	OPS += n


def phase_errors():
	global OPS
	g = parso.load_grammar(version='3.12')
	bad = SRC.replace('return', 'retrun (', 3)
	t = g.parse(bad)
	errs = list(g.iter_errors(t))
	RESULT['errors'] = [len(errs), [e.code for e in errs][:5]]
	RESULT['bad_roundtrip'] = t.get_code() == bad
	OPS += len(errs)
