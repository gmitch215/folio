P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'paths', 'components', 'centrality', 'tree']


def phase_gen():
	global G, OPS
	r = lcg(7)
	n = P['n']
	G = networkx.Graph()
	G.add_nodes_from(range(n))
	for i in range(1, n):
		G.add_edge(i, r() % i, weight=1 + r() % 20)
	for _ in range(P['m']):
		a, b = r() % n, r() % n
		if a != b:
			G.add_edge(a, b, weight=1 + r() % 20)
	RESULT['size'] = [G.number_of_nodes(), G.number_of_edges()]
	OPS += G.number_of_edges()


def phase_paths():
	global OPS
	d = networkx.single_source_dijkstra_path_length(G, 0, weight='weight')
	RESULT['dijkstra'] = [len(d), sum(d.values()), max(d.values())]
	b = dict(networkx.bfs_successors(G, 0))
	RESULT['bfs'] = len(b)
	p = networkx.shortest_path(G, 0, P['n'] - 1, weight='weight')
	RESULT['path'] = [len(p), networkx.path_weight(G, p, 'weight')]
	OPS += G.number_of_edges()


def phase_components():
	global OPS
	H2 = networkx.Graph(G)
	H2.remove_nodes_from([v for v in G if v % 7 == 0])
	comps = sorted(len(c) for c in networkx.connected_components(H2))
	RESULT['components'] = [len(comps), comps[-5:]]
	tri = networkx.triangles(G)
	RESULT['triangles'] = sum(tri.values()) // 3
	RESULT['clustering'] = round(networkx.average_clustering(G), 8)
	OPS += G.number_of_nodes()


def phase_centrality():
	global OPS
	bc = networkx.betweenness_centrality(G, k=P['k'], seed=5, normalized=True)
	top = sorted(bc.items(), key=lambda kv: (-kv[1], kv[0]))[:5]
	RESULT['betweenness'] = [[v, round(c, 8)] for v, c in top]
	dc = networkx.degree_centrality(G)
	RESULT['degree'] = round(sum(dc.values()), 8)
	OPS += P['k'] * G.number_of_edges()


def phase_tree():
	global OPS
	T = networkx.minimum_spanning_tree(G, weight='weight')
	RESULT['mst'] = [T.number_of_edges(), sum(w for _, _, w in T.edges(data='weight'))]
	core = networkx.core_number(G)
	RESULT['core'] = max(core.values())
	OPS += G.number_of_edges()
