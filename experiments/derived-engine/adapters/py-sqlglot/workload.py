import sqlglot
from sqlglot import exp

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'parse', 'transpile', 'rewrite']


def phase_gen():
	global SQL, OPS
	r = lcg(51)
	SQL = []
	for i in range(P['n']):
		SQL.append("SELECT a.id, COUNT(*) AS n, SUM(b.price * 1.1) AS tot, CASE WHEN a.k > %d THEN 'hi' ELSE 'lo' END AS lvl FROM t%d AS a LEFT JOIN u AS b ON b.id = a.id WHERE a.k BETWEEN %d AND %d AND a.name LIKE '%s%%' GROUP BY a.id HAVING COUNT(*) > %d ORDER BY n DESC LIMIT %d" % (r() % 99, i % 7, r() % 10, 10 + r() % 90, words(r, 1), r() % 5, 1 + r() % 50))
		SQL.append("WITH x AS (SELECT id, ROW_NUMBER() OVER (PARTITION BY k ORDER BY id) AS rn FROM t%d) SELECT x.id, COALESCE(y.v, 0) + %d FROM x JOIN y ON y.id = x.id WHERE x.rn <= %d" % (i % 5, r() % 100, 1 + r() % 9))
	OPS += len(SQL)


def phase_parse():
	global TREES, OPS
	TREES = [sqlglot.parse_one(s) for s in SQL]
	n = sum(1 for t in TREES for _ in t.walk())
	RESULT['parse'] = [len(TREES), n]
	OPS += n


def phase_transpile():
	global OPS
	for d in ('postgres', 'mysql', 'bigquery', 'snowflake'):
		out = [t.sql(dialect=d) for t in TREES]
		RESULT['to_' + d] = [sum(len(o) for o in out), H('\n'.join(out))]
	pretty = [t.sql(pretty=True) for t in TREES[:200]]
	RESULT['pretty'] = H('\n'.join(pretty))
	OPS += len(TREES) * 4


def phase_rewrite():
	global OPS
	cols = 0
	tabs = []
	for t in TREES:
		cols += len(list(t.find_all(exp.Column)))
		tabs.extend(sorted({x.name for x in t.find_all(exp.Table)}))
	RESULT['refs'] = [cols, H(tabs)]
	out = []
	for t in TREES[:300]:
		t2 = t.transform(lambda n: exp.column('renamed') if isinstance(n, exp.Column) and n.name == 'id' else n)
		out.append(t2.sql())
	RESULT['transform'] = H('\n'.join(out))
	OPS += cols
