from lark import Lark, Transformer

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'lalr', 'earley']

CALC = r'''
?start: expr
?expr: expr "+" term -> add
     | expr "-" term -> sub
     | term
?term: term "*" atom -> mul
     | term "%" atom -> mod
     | atom
?atom: NUMBER -> num
     | "-" atom -> neg
     | "(" expr ")"
%import common.NUMBER
%import common.WS
%ignore WS
'''

JSONG = r'''
?value: object | array | string | NUMBER -> number | "true" -> true | "false" -> false | "null" -> null
array: "[" [value ("," value)*] "]"
object: "{" [pair ("," pair)*] "}"
pair: string ":" value
string: ESCAPED_STRING
%import common.ESCAPED_STRING
%import common.NUMBER
%import common.WS
%ignore WS
'''


class Calc(Transformer):
	def num(self, t): return int(t[0])
	def neg(self, t): return -t[0]
	def add(self, t): return t[0] + t[1]
	def sub(self, t): return t[0] - t[1]
	def mul(self, t): return t[0] * t[1]
	def mod(self, t): return t[0] % t[1] if t[1] else 0


class Js(Transformer):
	def number(self, t): return float(t[0])
	def string(self, t): return t[0][1:-1]
	def true(self, t): return True
	def false(self, t): return False
	def null(self, t): return None
	def array(self, t): return list(t)
	def object(self, t): return dict(t)
	def pair(self, t): return tuple(t)


def expr(r, d):
	if d == 0 or r() % 4 == 0:
		return str(r() % 50)
	op = '+-*%'[r() % 4]
	a, b = expr(r, d - 1), expr(r, d - 1)
	return '(%s %s %s)' % (a, op, b) if r() % 2 else '%s %s %s' % (a, op, b)


def phase_gen():
	global EXPRS, DOCS, OPS
	r = lcg(31)
	EXPRS = [expr(r, 5) for _ in range(P['n'])]
	DOCS = [json.dumps({'id': i, 'name': words(r, 2), 'tags': [words(r, 1) for _ in range(r() % 4)], 'ok': bool(r() & 1), 'n': None, 'x': (r() % 1000) / 8})
		for i in range(P['n'] // 2)]
	OPS += len(EXPRS) + len(DOCS)


def phase_lalr():
	global OPS
	lp = Lark(CALC, parser='lalr')
	vals = [Calc().transform(lp.parse(e)) for e in EXPRS]
	RESULT['calc'] = [len(vals), sum(vals), H(vals)]
	jp = Lark(JSONG, start='value', parser='lalr')
	parsed = [Js().transform(jp.parse(d)) for d in DOCS]
	RESULT['json'] = [len(parsed), H(json.dumps(parsed, sort_keys=True))]
	OPS += len(vals) + len(parsed)


def phase_earley():
	global OPS
	ep = Lark(CALC, parser='earley', ambiguity='resolve')
	vals = [Calc().transform(ep.parse(e)) for e in EXPRS[:P['e']]]
	RESULT['earley'] = [len(vals), sum(vals), H(vals)]
	OPS += len(vals)
