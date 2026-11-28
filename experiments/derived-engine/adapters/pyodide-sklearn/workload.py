import numpy as np
from sklearn.cluster import KMeans
from sklearn.linear_model import LinearRegression, LogisticRegression
from sklearn.neighbors import KNeighborsClassifier
from sklearn.tree import DecisionTreeClassifier

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'linear', 'kmeans', 'logreg', 'tree', 'knn']
CENTERS = [(0, 0), (1000, 0), (0, 1000), (1000, 1000)]
W = [3, -2, 5, 0, 7]


def phase_gen():
	global X, YL, XC, LC, XT, YT, OPS
	n = P['n']
	r = lcg(11)
	X = np.array([[r() % 100 for _ in range(5)] for _ in range(n)], dtype=np.int64)
	YL = X @ np.array(W, dtype=np.int64) + 11
	lab = [r() % 4 for _ in range(n)]
	LC = np.array(lab, dtype=np.int64)
	XC = np.array([[CENTERS[c][0] + r() % 81 - 40, CENTERS[c][1] + r() % 81 - 40] for c in lab], dtype=np.float64)
	XT = np.array([[r() % 100, r() % 100] for _ in range(n)], dtype=np.int64)
	YT = (XT[:, 0] > 50).astype(np.int64) + 2 * (XT[:, 1] > 30).astype(np.int64)
	OPS += n * 12


def phase_linear():
	global OPS
	m = LinearRegression().fit(X, YL)
	co = [float(c) for c in m.coef_]
	pred = np.rint(m.predict(X)).astype(np.int64)
	RESULT['linear'] = {'coef': [int(round(c)) for c in co], 'intercept': int(round(float(m.intercept_))),
		'close': bool(max(abs(c - round(c)) for c in co) < 1e-6), 'pred': bool((pred == YL).all())}
	OPS += P['n'] * 25


def phase_kmeans():
	global OPS
	km = KMeans(n_clusters=4, n_init=3, random_state=0).fit(XC)
	lab = km.labels_
	groups = [set(lab[LC == c].tolist()) for c in range(4)]
	RESULT['kmeans'] = {'pure': all(len(g) == 1 for g in groups),
		'distinct': len({next(iter(g)) for g in groups if len(g) == 1}) == 4,
		'sizes': sorted(int(v) for v in np.bincount(lab, minlength=4))}
	OPS += P['n'] * 4 * 30


def phase_logreg():
	global OPS
	sel = (LC == 0) | (LC == 3)
	Xs, ys = XC[sel] / 1000.0, (LC[sel] == 3).astype(np.int64)
	m = LogisticRegression(max_iter=1000).fit(Xs, ys)
	RESULT['logreg'] = {'rows': int(sel.sum()), 'acc_exact': bool(float(m.score(Xs, ys)) == 1.0)}
	OPS += int(sel.sum()) * 100


def phase_tree():
	global OPS
	h = P['n'] // 2
	t = DecisionTreeClassifier(random_state=0).fit(XT[:h], YT[:h])
	RESULT['tree'] = {'train': bool(float(t.score(XT[:h], YT[:h])) == 1.0), 'holdout': bool(float(t.score(XT[h:], YT[h:])) == 1.0),
		'classes': [int(c) for c in t.classes_]}
	OPS += h * 20


def phase_knn():
	global OPS
	k = KNeighborsClassifier(n_neighbors=5).fit(XC[::2], LC[::2])
	RESULT['knn'] = {'queries': int(len(LC[1::2])), 'all_correct': bool((k.predict(XC[1::2]) == LC[1::2]).all())}
	OPS += P['n'] * 10
