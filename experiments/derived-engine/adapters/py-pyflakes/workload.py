import io
import os

import pyflakes
from pyflakes import api, reporter

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'check', 'real']


def pysrc(r, i):
	return ('import os, sys, json\nfrom collections import %s\n\n\ndef f%d(a, b=None):\n    unused = %d\n    x = undefined_name_%d + a\n    try:\n        import re\n    except ImportError:\n        pass\n    for i in range(a):\n        print(i, b)\n    return f"{x}" if a else "%%s" %% (a, b)\n\n\nclass C%d:\n    def m(self):\n        return self.m2(lambda q: q + zz)\n    def m(self):\n        return 1\n') % (words(r, 1), i, r() % 9, i, i)


def phase_gen():
	global MODS, OPS
	r = lcg(5)
	MODS = [pysrc(r, i) for i in range(P['n'])]
	OPS += len(MODS)


def check(src, name):
	out, err = io.StringIO(), io.StringIO()
	n = api.check(src, name, reporter.Reporter(out, err))
	return n, out.getvalue() + err.getvalue()


def phase_check():
	global OPS
	msgs = [check(m, 'mod%d.py' % i) for i, m in enumerate(MODS)]
	RESULT['gen'] = [sum(n for n, _ in msgs), H('\n'.join(t for _, t in msgs))]
	OPS += len(MODS)


def phase_real():
	global OPS
	base = os.path.dirname(pyflakes.__file__)
	files = []
	for root, _, fs in sorted(os.walk(base)):
		files.extend(os.path.join(root, f) for f in fs if f.endswith('.py'))
	files.sort()
	files = files[:P['files']]
	res = []
	for f in files:
		src = open(f).read()
		res.append((f[len(base):], check(src, f[len(base):])))
	RESULT['real'] = [len(files), H(json.dumps(res))]
	OPS += len(files)
