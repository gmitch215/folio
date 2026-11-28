import io
import pandas as pd

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'ingest', 'join', 'groupby', 'sort']


def phase_gen():
	global CSV, DIM, OPS
	r = lcg(21)
	n = P['rows']
	lines = ['id,key,dim,amount,qty']
	for i in range(n):
		lines.append('%d,%d,%d,%d,%d' % (i, r() % P['keys'], r() % 1000, r() % 10000, r() % 50))
	CSV = '\n'.join(lines)
	dl = ['dim,region,weight']
	for d in range(1000):
		dl.append('%d,%d,%d' % (d, r() % 12, r() % 100))
	DIM = '\n'.join(dl)
	OPS += n


def phase_ingest():
	global df, dim, OPS
	df = pd.read_csv(io.StringIO(CSV))
	dim = pd.read_csv(io.StringIO(DIM))
	RESULT['ingest'] = {'rows': len(df), 'dim_rows': len(dim), 'amount': int(df.amount.sum()),
		'qty': int(df.qty.sum()), 'int_cols': sorted(c for c in df.columns if str(df[c].dtype).startswith('int'))}
	OPS += len(df)


def phase_join():
	global J, OPS
	J = df.merge(dim, on='dim', how='inner')
	RESULT['join'] = {'rows': len(J), 'weighted': int((J.amount * J.weight).sum())}
	OPS += len(J)


def phase_groupby():
	global OPS
	g = J.groupby('region').agg(n=('id', 'count'), s=('amount', 'sum'), lo=('amount', 'min'),
		hi=('amount', 'max'), q=('qty', 'sum'))
	RESULT['by_region'] = sha('\n'.join('%d|%d|%d|%d|%d|%d' % (k, *map(int, row)) for k, row in zip(g.index, g.values)))
	k = df.groupby('key').amount.sum()
	RESULT['by_key'] = {'groups': int(len(k)), 'digest': sha(','.join('%d:%d' % (a, b) for a, b in zip(k.index, k.values)))}
	OPS += len(J) + len(df)


def phase_sort():
	global OPS
	top = df.sort_values(['amount', 'id'], ascending=[False, True]).head(20).id.tolist()
	roll = df.amount.rolling(3).sum().dropna()
	RESULT['sort'] = {'top_ids': [int(v) for v in top], 'cum': int(df.amount.cumsum().iloc[-1]),
		'roll': int(roll.sum()), 'keylen': int(df.key.astype(str).str.len().sum())}
	OPS += len(df) * 3
