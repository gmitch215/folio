P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'format', 'parse', 'split']


def phase_gen():
	global SQL, OPS
	r = lcg(9)
	o = []
	for i in range(P['n']):
		o.append("select a.id, count(*) as n, 'x%d' from t%d a left join u on u.id = a.id where a.k > %d and a.name like '%s%%' -- %s\ngroup by a.id having count(*) > %d order by n desc limit %d;" % (i, i, r() % 99, words(r, 1), words(r, 2), r() % 5, 1 + r() % 50))
		o.append('insert into t%d (id, name, price) values (%d, \'%s\', %d.5), (%d, \'%s\', 2.25);' % (i, i, words(r, 2), r() % 100, i + 1, words(r, 1)))
		o.append('update t%d set price = price * 1.1, name = upper(name) where id in (select id from u where k between %d and %d);' % (i, r() % 10, 10 + r() % 90))
	SQL = '\n'.join(o)
	OPS += len(o)


def phase_format():
	global OPS
	out = sqlparse.format(SQL, reindent=True, keyword_case='upper', identifier_case='lower', strip_comments=True)
	RESULT['reindent'] = [len(SQL), len(out), H(out)]
	out2 = sqlparse.format(SQL, reindent_aligned=True, use_space_around_operators=True)
	RESULT['aligned'] = [len(out2), H(out2)]
	OPS += len(SQL)


def phase_parse():
	global OPS
	stmts = sqlparse.parse(SQL)
	kinds = {}
	toks = 0
	for s in stmts:
		kinds[s.get_type()] = kinds.get(s.get_type(), 0) + 1
		toks += len(list(s.flatten()))
	RESULT['parse'] = [len(stmts), sorted(kinds.items()), toks]
	OPS += toks


def phase_split():
	global OPS
	parts = sqlparse.split(SQL)
	RESULT['split'] = [len(parts), H('|'.join(parts))]
	OPS += len(parts)
