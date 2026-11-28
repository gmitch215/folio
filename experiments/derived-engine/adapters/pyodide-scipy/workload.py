import numpy as np
import scipy.integrate
import scipy.linalg
import scipy.optimize
import scipy.signal
import scipy.sparse
import scipy.special

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'sparse', 'convolve', 'linalg', 'special', 'quad', 'linprog']


def phase_gen():
	global ROWS, COLS, VALS, XV, A, B, OPS
	n, L = P['n'], P['L']
	r = lcg(41)
	ROWS, COLS, VALS = [], [], []
	for i in range(n):
		for _ in range(5):
			ROWS.append(i)
			COLS.append(r() % n)
			VALS.append(1 + r() % 9)
	XV = np.array([r() % 10 for _ in range(n)], dtype=np.int64)
	A = np.array([r() % 10 for _ in range(L)], dtype=np.int64)
	B = np.array([r() % 10 for _ in range(L)], dtype=np.int64)
	OPS += n * 10 + L * 2


def phase_sparse():
	global OPS
	n = P['n']
	M = scipy.sparse.csr_matrix((np.array(VALS, dtype=np.int64), (ROWS, COLS)), shape=(n, n))
	y = M @ XV
	yt = M.T @ XV
	RESULT['sparse'] = {'nnz': int(M.nnz), 'sum': int(y.sum()), 'digest': sha(','.join(str(v) for v in y.tolist())),
		'sum_t': int(yt.sum())}
	OPS += len(VALS) * 2


def phase_convolve():
	global OPS
	Z = scipy.signal.convolve(A, B, method='fft')
	Zi = np.rint(Z).astype(np.int64)
	RESULT['convolve'] = {'sum': int(Zi.sum()), 'digest': sha(','.join(str(v) for v in Zi.tolist())),
		'exact': bool(np.abs(Z - Zi).max() < 0.01)}
	OPS += P['L'] * 40


def phase_linalg():
	global OPS
	m = P['m']
	r = lcg(43)
	M = np.array([r() % 10 for _ in range(m * m)], dtype=np.int64).reshape(m, m) + np.eye(m, dtype=np.int64) * (10 * m)
	x = np.array([(i * 3) % 17 - 8 for i in range(m)], dtype=np.int64)
	s = scipy.linalg.solve(M.astype(np.float64), (M @ x).astype(np.float64))
	lu, piv = scipy.linalg.lu_factor(M.astype(np.float64))
	RESULT['linalg'] = {'xsum': int(np.rint(s).sum()), 'equal': bool((np.rint(s).astype(np.int64) == x).all()),
		'pivots': int(len(piv))}
	OPS += m ** 3 * 2


def phase_special():
	global OPS
	RESULT['special'] = {'comb': str(scipy.special.comb(200, 100, exact=True)), 'perm': str(scipy.special.perm(30, 12, exact=True)),
		'fact': str(scipy.special.factorial(25, exact=True))}
	OPS += 1000


def phase_quad():
	global OPS
	ok = []
	for k in range(1, 12):
		v, _ = scipy.integrate.quad(lambda t: t ** k, 0.0, 1.0)
		ok.append(bool(abs(v - 1.0 / (k + 1)) < 1e-9))
	RESULT['quad'] = ok
	OPS += 500


def phase_linprog():
	global OPS
	res = scipy.optimize.linprog([-1, -2], A_ub=[[1, 1], [1, 0], [0, 1]], b_ub=[4, 3, 3], bounds=[(0, None), (0, None)])
	RESULT['linprog'] = {'status': int(res.status), 'fun': int(round(res.fun)), 'x': [int(round(v)) for v in res.x]}
	OPS += 100
