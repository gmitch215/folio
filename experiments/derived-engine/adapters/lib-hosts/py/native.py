# native golden for an l11 python adapter: usage python3 -I native.py <adapter dir> [size...]
# runs the same gen.py, text.py and workload.py as the Pyodide host and writes golden/<size>.json and .sha256
import hashlib
import json
import os
import sys

adir = os.path.abspath(sys.argv[1])
here = os.path.dirname(os.path.abspath(__file__))
app = json.load(open(os.path.join(adir, 'app.json')))
data = os.path.join(os.path.dirname(os.path.dirname(adir)), 'adapters-data', app['id'])
params = json.load(open(os.path.join(adir, 'params.json')))
sizes = sys.argv[2:] or list(params)
os.makedirs(os.path.join(adir, 'golden'), exist_ok=True)
sys.dont_write_bytecode = True
for size in sizes:
	g = {'__name__': '__main__', 'PARAMS_JSON': json.dumps(params[size]), 'json': json, 'sys': sys}
	sys.path.insert(0, os.path.join(data, 'site'))
	for m in app['imports']:
		g[m.split('.')[0]] = __import__(m)
	for f in (os.path.join(here, '..', '..', 'lib', 'py', 'gen.py'), os.path.join(here, 'text.py'), os.path.join(adir, 'workload.py')):
		exec(compile(open(f).read(), f, 'exec'), g)
	for p in g['PHASES']:
		g['phase_' + p]()
	out = json.dumps(g['RESULT'], sort_keys=True)
	open(os.path.join(adir, 'golden', size + '.json'), 'w').write(out)
	open(os.path.join(adir, 'golden', size + '.sha256'), 'w').write(hashlib.sha256(out.encode()).hexdigest() + '\n')
	print(app['id'], size, len(out), hashlib.sha256(out.encode()).hexdigest()[:12])
	sys.path.pop(0)
