import sys, os, json, re, heapq, hashlib, zlib, sqlite3, collections

DATA, SIZE = sys.argv[1], sys.argv[2]
P = {
	's': dict(rec=20000, corp=2000000, rows=50000, nodes=20000, edges=100000, lzw=262144),
	'm': dict(rec=50000, corp=6000000, rows=250000, nodes=100000, edges=500000, lzw=1000000),
}[SIZE]


def mark(name):
	print('@@FOLIO:' + name, flush=True)


class Lcg:
	def __init__(self, seed):
		self.s = seed

	def next(self):
		self.s = (self.s * 6364136223846793005 + 1442695040888963407) & 0xFFFFFFFFFFFFFFFF
		return self.s >> 33


def h(b):
	return hashlib.sha256(b).hexdigest()[:16]


def doc(n):
	r = Lcg(7)
	words = ['alpha', 'beta', 'gamma', 'delta', 'omega', 'sigma', 'kappa', 'theta']
	out = []
	for i in range(n):
		out.append({
			'id': i,
			'name': words[r.next() % 8] + '-' + str(r.next() % 1000),
			'score': (r.next() % 100000) / 100.0,
			'tags': [words[r.next() % 8] for _ in range(r.next() % 5)],
			'nested': {'a': r.next() % 50, 'b': [r.next() % 9 for _ in range(4)], 'ok': bool(r.next() & 1)},
			'note': None if r.next() % 7 == 0 else 'n' * (r.next() % 20),
		})
	return {'records': out, 'count': n}


def t_json():
	d = doc(P['rec'])
	s = json.dumps(d, sort_keys=True)
	d2 = json.loads(s)
	assert d2 == d
	s2 = json.dumps(d2, sort_keys=True, indent=1)
	print('json', len(s), h(s.encode()), len(s2), h(s2.encode()))


def t_regex():
	with open(os.path.join(DATA, 'corpus.txt'), 'rb') as f:
		text = f.read(P['corp']).decode('latin-1')
	words = re.findall(r'[A-Za-z_][A-Za-z0-9_]{2,}', text)
	cnt = collections.Counter(words)
	top = sorted(cnt.items(), key=lambda kv: (-kv[1], kv[0]))[:10]
	defs = re.findall(r'^\s*(?:def|class)\s+([A-Za-z_]\w*)', text, re.M)
	nums = re.findall(r'\b\d+\.\d+\b', text)
	strs = re.findall(r"'([^'\\\n]{0,40})'", text)
	sub = re.sub(r'\s+', ' ', text)
	print('regex', len(words), len(cnt), top[:3], len(defs), h('|'.join(sorted(set(defs))).encode()), len(nums), len(strs), len(sub), h(sub.encode('latin-1')))


def t_sqlite():
	db = sqlite3.connect(':memory:')
	db.execute('pragma temp_store = memory')
	db.execute('create table t(id integer primary key, k integer, grp text, v real)')
	db.execute('create table g(grp text primary key, w integer)')
	r = Lcg(11)
	groups = ['g%02d' % i for i in range(40)]
	db.executemany('insert into g values(?,?)', [(g, i * 3 + 1) for i, g in enumerate(groups)])
	rows = [(i, r.next() % 5000, groups[r.next() % 40], (r.next() % 100000) / 7.0) for i in range(P['rows'])]
	db.executemany('insert into t values(?,?,?,?)', rows)
	db.execute('create index tk on t(k)')
	a = db.execute('select grp, count(*), round(sum(v), 1), max(k) from t group by grp order by grp').fetchall()
	b = db.execute('select g.grp, round(sum(t.v * g.w), 0) from t join g on g.grp = t.grp where t.k < 2500 group by g.grp order by 2 desc, 1 limit 5').fetchall()
	c = db.execute('select k, count(*) from t group by k having count(*) > 0 order by 2 desc, 1 limit 5').fetchall()
	d = db.execute('select count(*) from t where k between 100 and 200').fetchone()
	db.execute('delete from t where k % 3 = 0')
	e = db.execute('select count(*), sum(k) from t').fetchone()
	print('sqlite', h(repr(a).encode()), h(repr(b).encode()), c, d, e)
	db.close()


def t_graph():
	n, m = P['nodes'], P['edges']
	r = Lcg(5)
	adj = [[] for _ in range(n)]
	for _ in range(m):
		a, b, w = r.next() % n, r.next() % n, 1 + r.next() % 100
		adj[a].append((b, w))
		adj[b].append((a, w))
	dist = {0: 0}
	pq = [(0, 0)]
	done = set()
	while pq:
		d, u = heapq.heappop(pq)
		if u in done:
			continue
		done.add(u)
		for v, w in adj[u]:
			nd = d + w
			if nd < dist.get(v, 1 << 60):
				dist[v] = nd
				heapq.heappush(pq, (nd, v))
	far = heapq.nlargest(3, dist.items(), key=lambda kv: (kv[1], kv[0]))
	print('graph', len(dist), sum(dist.values()), far)


def lzw(data):
	table = {bytes([i]): i for i in range(256)}
	w = b''
	out = []
	for c in data:
		wc = w + bytes([c])
		if wc in table:
			w = wc
		else:
			out.append(table[w])
			table[wc] = len(table)
			w = bytes([c])
	if w:
		out.append(table[w])
	return out


def unlzw(codes):
	table = {i: bytes([i]) for i in range(256)}
	w = table[codes[0]]
	res = [w]
	for k in codes[1:]:
		e = table[k] if k in table else w + w[:1]
		res.append(e)
		table[len(table)] = w + e[:1]
		w = e
	return b''.join(res)


def t_compress():
	with open(os.path.join(DATA, 'corpus.txt'), 'rb') as f:
		raw = f.read(P['corp'])
	res = []
	for lvl in (1, 6, 9):
		z = zlib.compress(raw, lvl)
		assert zlib.decompress(z) == raw
		res.append((lvl, len(z)))
	small = raw[:P['lzw']]
	codes = lzw(small)
	assert unlzw(codes) == small
	print('compress', res, len(codes), h(repr(codes[:1000]).encode()), zlib.crc32(raw), h(raw))


mark('init')
t_json()
mark('json')
t_regex()
mark('regex')
t_sqlite()
mark('sqlite')
t_graph()
mark('graph')
t_compress()
mark('done')
