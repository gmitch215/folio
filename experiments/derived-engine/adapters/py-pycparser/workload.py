from pycparser import c_ast, c_generator, c_parser

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'parse', 'visit', 'generate']


def csrc(r, n):
	o = ['typedef unsigned int u32;', 'struct node { int key; struct node *left, *right; char name[16]; };']
	for i in range(n):
		o.append('static int f%d(int a, u32 b, struct node *p) {\n    int acc = %d;\n    for (int i = 0; i < a; i++) { if (p && p->key > i) acc += (b << 2) ^ i; else acc -= i * %d; }\n    while (acc > %d) acc >>= 1;\n    switch (a %% 3) { case 0: acc++; break; case 1: acc += p ? p->key : 0; break; default: acc--; }\n    return acc > 0 ? acc : -acc;\n}' % (i, r() % 100, r() % 7, 1000 + r() % 9000))
	return '\n'.join(o)


def phase_gen():
	global SRC, OPS
	SRC = csrc(lcg(71), P['n'])
	OPS += P['n']


def phase_parse():
	global AST, OPS
	AST = c_parser.CParser().parse(SRC, filename='gen.c')
	RESULT['externals'] = len(AST.ext)
	OPS += len(SRC)


class Counter(c_ast.NodeVisitor):
	def __init__(self):
		self.c = {}

	def generic_visit(self, node):
		k = type(node).__name__
		self.c[k] = self.c.get(k, 0) + 1
		for _, ch in node.children():
			self.visit(ch)


def phase_visit():
	global OPS
	v = Counter()
	v.visit(AST)
	RESULT['nodes'] = [sum(v.c.values()), sorted(v.c.items())]
	OPS += sum(v.c.values())


def phase_generate():
	global OPS
	out = c_generator.CGenerator().visit(AST)
	RESULT['generated'] = [len(out), H(out)]
	ast2 = c_parser.CParser().parse(out, filename='gen2.c')
	RESULT['reparse'] = len(ast2.ext)
	OPS += len(out)
