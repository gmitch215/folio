# shared by the l11 python workloads (runs after lib/py/gen.py, which defines lcg, sha and canon)
import hashlib

WORDS = ['alpha', 'beta', 'gamma', 'delta', 'omega', 'sigma', 'kappa', 'theta', 'lambda', 'zeta', 'river',
	'stone', 'cloud', 'forest', 'ember', 'harbor', 'signal', 'window', 'garden', 'bridge', 'copper', 'meadow']


def H(s):
	if not isinstance(s, (bytes, bytearray)):
		s = str(s).encode()
	return hashlib.sha256(s).hexdigest()[:16]


def words(r, n):
	return ' '.join(WORDS[r() % len(WORDS)] for _ in range(n))


def sentence(r):
	s = words(r, 4 + r() % 9)
	return s[0].upper() + s[1:] + '.!?.'[r() % 4]


def paragraph(r, n=4):
	return ' '.join(sentence(r) for _ in range(n))


def mdoc(r, n):
	o = []
	for i in range(n):
		o.append('## Section %d %s' % (i, words(r, 2)))
		o.append('%s *%s* and **%s** with a [link](http://example.com/%s?id=%d) and `code%d`.' % (paragraph(r, 3), words(r, 2), words(r, 2), words(r, 1), i, i))
		o.append('- %s\n- %s\n  - %s\n- %s' % (sentence(r), sentence(r), words(r, 3), sentence(r)))
		o.append('1. %s\n2. %s\n3. %s' % (words(r, 3), words(r, 3), words(r, 3)))
		o.append('> ' + sentence(r))
		o.append('```\ndef f%d():\n    return %d\n```' % (i, r() % 100))
		if i % 3 == 0:
			o.append('| a | b | c |\n|---|---|---|\n| %s | %d | %s |' % (words(r, 1), r() % 100, words(r, 1)))
	return '\n\n'.join(o) + '\n'


def tree(r, n):
	rows = []
	for i in range(n):
		rows.append({
			'id': i, 'name': words(r, 2), 'price': (r() % 100000) / 100,
			'tags': [WORDS[r() % len(WORDS)] for _ in range(1 + r() % 4)],
			'owner': {'first': words(r, 1).title(), 'last': words(r, 1).title(), 'age': 18 + r() % 60},
			'active': (r() & 1) == 1,
		})
	return rows
