import sympy as sp

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'expand', 'factor', 'det', 'integrate', 'solve', 'simplify']
x, y, i = sp.symbols('x y i')


def phase_gen():
	global COEF, OPS
	r = lcg(3)
	COEF = [r() % 21 - 10 for _ in range(P['ncoef'])]
	OPS += len(COEF)


def phase_expand():
	global OPS
	k = P['k']
	poly = sp.Poly(sp.expand((x + y) ** k), x, y)
	cs = [int(poly.coeff_monomial(x ** j * y ** (k - j))) for j in range(k + 1)]
	RESULT['expand'] = {'terms': len(cs), 'digest': sha(','.join(str(c) for c in cs))}
	OPS += k * k


def phase_factor():
	global OPS
	n = P['nf']
	content, facs = sp.factor_list(x ** n - 1)
	RESULT['factor'] = {'content': int(content), 'degrees': sorted(int(sp.degree(f, x)) for f, _ in facs),
		'multiplicities': sorted(int(m) for _, m in facs)}
	OPS += n


def phase_det():
	global OPS
	h = P['hil']
	d = sp.Matrix(h, h, lambda a, b: sp.Rational(1, a + b + 1)).det()
	RESULT['det'] = str(d)
	OPS += h ** 3


def phase_integrate():
	global OPS
	p = sum(c * x ** j for j, c in enumerate(COEF))
	RESULT['integrate'] = {'unit': str(sp.integrate(p, (x, 0, 1))), 'span': str(sp.integrate(p, (x, -1, 2))),
		'squares': int(sp.summation(i ** 2, (i, 1, 10 ** 6)))}
	OPS += len(COEF) * 10


def phase_solve():
	global OPS
	m = P['m']
	r = lcg(17)
	A = [[r() % 9 - 4 for _ in range(m)] for _ in range(m)]
	for j in range(m):
		A[j][j] += 40
	xs = [(j * 5) % 11 - 5 for j in range(m)]
	b = [sum(A[a][c] * xs[c] for c in range(m)) for a in range(m)]
	sol = sp.Matrix(A).LUsolve(sp.Matrix(b))
	RESULT['solve'] = {'x': [str(v) for v in sol], 'match': [int(v) for v in sol] == xs}
	OPS += m ** 3


def phase_simplify():
	global OPS
	k = P['k'] % 12 + 4
	geo = sp.cancel((x ** k - 1) / (x - 1))
	RESULT['simplify'] = {
		'cancel': sp.expand(geo - sum(x ** j for j in range(k))) == 0,
		'trig': sp.simplify(sp.sin(x) ** 2 + sp.cos(x) ** 2) == 1,
		'binom': sp.simplify(sp.expand((x + 1) ** 6) - (x + 1) ** 6) == 0,
	}
	OPS += 100
