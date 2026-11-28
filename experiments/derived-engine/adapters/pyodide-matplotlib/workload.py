import hashlib
import io
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
import numpy as np
from PIL import Image

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'figimage', 'plots', 'hist']


def hb(b):
	return hashlib.sha256(bytes(b)).hexdigest()


def phase_gen():
	global ARR, DATA, OPS
	n = P['n']
	r = lcg(31)
	flat = []
	for _ in range(n * n):
		v = r()
		flat += [v & 255, (v >> 8) & 255, (v >> 16) & 255, 255]
	ARR = np.array(flat, dtype=np.uint8).reshape(n, n, 4)
	DATA = [r() % 100 for _ in range(P['pts'])]
	OPS += n * n + len(DATA)


def phase_figimage():
	global OPS
	n = P['n']
	fig = plt.figure(figsize=((n + 40) / 100, (n + 40) / 100), dpi=100)
	fig.figimage(ARR, xo=20, yo=20, origin='upper')
	buf = io.BytesIO()
	fig.savefig(buf, format='png', dpi=100)
	plt.close(fig)
	png = buf.getvalue()
	im = Image.open(io.BytesIO(png)).convert('RGBA')
	RESULT['figimage'] = {'signature': png[:8] == b'\x89PNG\r\n\x1a\n', 'size': list(im.size),
		'region': hb(im.crop((20, 20, 20 + n, 20 + n)).tobytes())}
	OPS += n * n


def phase_plots():
	global OPS
	sizes = []
	ink = 0
	xs = np.arange(P['pts']) / 10.0
	for k in range(P['figs']):
		fig, ax = plt.subplots(figsize=(6.4, 4.8), dpi=100)
		ax.plot(xs, np.sin(xs + k), label='sin %d' % k)
		ax.scatter(xs[::7], np.cos(xs[::7]), s=4)
		ax.bar([1, 2, 3], [3 + k, 1, 2])
		ax.set_title('figure %d' % k)
		ax.legend()
		buf = io.BytesIO()
		fig.savefig(buf, format='png')
		plt.close(fig)
		im = Image.open(io.BytesIO(buf.getvalue())).convert('L')
		sizes.append(list(im.size))
		ink += 1 if min(im.tobytes()) < 128 else 0
	RESULT['plots'] = {'count': len(sizes), 'sizes': sorted({tuple(s) for s in sizes}).__len__(),
		'dims': sizes[0], 'ink': ink == len(sizes), 'open': len(plt.get_fignums())}
	OPS += P['figs'] * 100


def phase_hist():
	global OPS
	fig, ax = plt.subplots()
	counts, edges, _ = ax.hist(DATA, bins=list(range(0, 101, 5)))
	plt.close(fig)
	RESULT['hist'] = {'counts': [int(c) for c in counts], 'edges': int(len(edges))}
	OPS += len(DATA)
