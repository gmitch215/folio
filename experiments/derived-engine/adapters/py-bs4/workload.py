from bs4 import BeautifulSoup

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'parse', 'query', 'edit']


def page(r, n):
	o = ['<!DOCTYPE html><html><head><meta charset="utf-8"><title>%s</title><style>p{color:red}</style></head><body>' % words(r, 3)]
	for i in range(n):
		o.append('<div class="c%d" id="d%d"><h2>%s</h2><p>%s <a href="/x/%d?q=1&amp;r=2">link</a> <em>%s</em></p><ul><li>%s<li>%s</ul><table><tr><td>%d<td>%s</table><br><img src="i%d.png" alt="a &lt; b"></div>' % (
			i % 5, i, words(r, 3), paragraph(r, 2), i, words(r, 2), words(r, 2), words(r, 2), r() % 100, words(r, 1), i))
	o.append('</body></html>')
	return '\n'.join(o)


def phase_gen():
	global PAGES, OPS
	PAGES = [page(lcg(1), P['n']), page(lcg(2), P['n'])]
	OPS += P['n'] * 2


def phase_parse():
	global SOUPS, OPS
	SOUPS = [BeautifulSoup(p, 'html.parser') for p in PAGES]
	RESULT['elements'] = [len(s.find_all(True)) for s in SOUPS]
	OPS += len(PAGES[0])


def phase_query():
	global OPS
	s = SOUPS[0]
	RESULT['css1'] = len(s.select('div.c3 > p a[href^="/x/"]'))
	RESULT['css2'] = len(s.select('ul li:nth-of-type(2)'))
	RESULT['css3'] = [e['id'] for e in s.select('div#d7, div#d13')]
	RESULT['links'] = H([a['href'] for a in s.find_all('a')])
	RESULT['text'] = H(s.get_text(' ', strip=True))
	RESULT['tags'] = H(sorted({t.name for t in s.find_all(True)}))
	OPS += len(s.find_all(True))


def phase_edit():
	global OPS
	s = SOUPS[1]
	for a in s.find_all('a'):
		a['rel'] = 'nofollow'
	for e in s.select('em'):
		e.name = 'strong'
	for d in s.select('div.c0'):
		d.decompose()
	out = s.prettify()
	RESULT['pretty'] = [len(out), H(out)]
	RESULT['str'] = H(str(s))
	OPS += len(out)
