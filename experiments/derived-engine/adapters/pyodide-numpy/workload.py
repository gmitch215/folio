import numpy as np

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'matmul', 'fft', 'solve', 'hist']


def phase_gen():
	global A, B, X, Y, OPS
	n, L = P['n'], P['L']
	r = lcg(7)
	A = np.array([r() % 100 for _ in range(n * n)], dtype=np.int64).reshape(n, n)
	B = np.array([r() % 100 for _ in range(n * n)], dtype=np.int64).reshape(n, n)
	X = np.array([r() % 10 for _ in range(L)], dtype=np.int64)
	Y = np.array([r() % 10 for _ in range(L)], dtype=np.int64)
	OPS += 2 * n * n + 2 * L


def phase_matmul():
	global C, OPS
	C = A @ B
	n = P['n']
	RESULT['matmul'] = {
		'sum': int(C.sum()),
		'trace': int(np.trace(C)),
		'rows': sha(','.join(str(v) for v in C.sum(axis=1).tolist())),
		'head': [int(v) for v in C[0, :8]],
	}
	OPS += n * n * n


def phase_fft():
	global OPS
	L = P['L']
	nfft = 1
	while nfft < 2 * L - 1:
		nfft *= 2
	Z = np.fft.irfft(np.fft.rfft(X, nfft) * np.fft.rfft(Y, nfft), nfft)[:2 * L - 1]
	Zi = np.rint(Z).astype(np.int64)
	RESULT['fft'] = {
		'sum': int(Zi.sum()),
		'hash': sha(','.join(str(v) for v in Zi.tolist())),
		'exact': bool(np.abs(Z - Zi).max() < 0.01),
	}
	OPS += nfft * 20


def phase_solve():
	global OPS
	m = P['m']
	r = lcg(99)
	M = np.array([r() % 10 for _ in range(m * m)], dtype=np.int64).reshape(m, m)
	M += np.eye(m, dtype=np.int64) * (10 * m)
	x = np.array([(i * 7) % 13 - 6 for i in range(m)], dtype=np.int64)
	b = M @ x
	s = np.linalg.solve(M.astype(np.float64), b.astype(np.float64))
	xr = np.rint(s).astype(np.int64)
	RESULT['solve'] = {
		'xsum': int(xr.sum()),
		'equal': bool((xr == x).all()),
		'close': bool(np.abs(s - xr).max() < 1e-6),
	}
	OPS += m * m * m


def phase_hist():
	global OPS
	V = (A * B) % 97
	counts = np.bincount(V.ravel(), minlength=97)
	srt = np.sort(A.ravel())
	RESULT['hist'] = {
		'counts': sha(','.join(str(v) for v in counts.tolist())),
		'argmax': int(np.argmax(counts)),
		'unique': int(len(np.unique(A))),
		'median': int(srt[len(srt) // 2]),
	}
	OPS += A.size * 4
