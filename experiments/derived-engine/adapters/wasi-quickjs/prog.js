const isQ = typeof std !== 'undefined';
const args = isQ ? scriptArgs.slice(1) : process.argv.slice(2);
const DATA = args[0];
const SIZE = args[1];
const P = {
	s: {
		rec: 20000,
		corp: 2000000,
		nodes: 20000,
		edges: 100000,
		fib: 3000,
		fac: 800,
		sortn: 200000
	},
	m: {
		rec: 60000,
		corp: 6000000,
		nodes: 60000,
		edges: 300000,
		fib: 9000,
		fac: 2000,
		sortn: 600000
	}
}[SIZE];

function out(s) {
	if (isQ) {
		std.out.puts(s + '\n');
		std.out.flush();
	} else process.stdout.write(s + '\n');
}
const mark = (n) => out('@@FOLIO:' + n);

function readBytes(path, n) {
	if (!isQ) return new Uint8Array(require('fs').readFileSync(path).subarray(0, n));
	const fd = os.open(path, os.O_RDONLY);
	const buf = new ArrayBuffer(n);
	let got = 0;
	while (got < n) {
		const r = os.read(fd, buf, got, n - got);
		if (r <= 0) break;
		got += r;
	}
	os.close(fd);
	return new Uint8Array(buf, 0, got);
}
function latin1(u8) {
	let s = '';
	for (let i = 0; i < u8.length; i += 8192)
		s += String.fromCharCode.apply(null, u8.subarray(i, i + 8192));
	return s;
}

let seed = 1;
const rnd = () => {
	seed = Number((BigInt(seed) * 16807n) % 2147483647n);
	return seed;
};
const lcg = (s) => {
	let x = s;
	return () => {
		x = (Math.imul(x, 1664525) + 1013904223) >>> 0;
		return x >>> 8;
	};
};

// 32-bit sha-like checksum so no host crypto is needed
function h(s) {
	let a = 0x811c9dc5 >>> 0,
		b = 0x1234567 >>> 0;
	for (let i = 0; i < s.length; i++) {
		a = Math.imul(a ^ s.charCodeAt(i), 16777619) >>> 0;
		b = (Math.imul(b, 31) + s.charCodeAt(i)) >>> 0;
	}
	return a.toString(16).padStart(8, '0') + b.toString(16).padStart(8, '0');
}

function doc(n) {
	const r = lcg(7);
	const words = ['alpha', 'beta', 'gamma', 'delta', 'omega', 'sigma', 'kappa', 'theta'];
	const recs = [];
	for (let i = 0; i < n; i++) {
		const tags = [];
		const nt = r() % 5;
		for (let j = 0; j < nt; j++) tags.push(words[r() % 8]);
		recs.push({
			id: i,
			name: words[r() % 8] + '-' + (r() % 1000),
			score: (r() % 100000) / 100,
			tags,
			nested: { a: r() % 50, b: [r() % 9, r() % 9, r() % 9, r() % 9], ok: (r() & 1) === 1 },
			note: r() % 7 === 0 ? null : 'n'.repeat(r() % 20)
		});
	}
	return { records: recs, count: n };
}

function tJson() {
	const d = doc(P.rec);
	const s = JSON.stringify(d);
	const d2 = JSON.parse(s);
	if (JSON.stringify(d2) !== s) throw new Error('json mismatch');
	const s2 = JSON.stringify(d2, null, 1);
	out('json ' + s.length + ' ' + h(s) + ' ' + s2.length + ' ' + h(s2));
}

function tRegex() {
	const text = latin1(readBytes(DATA + '/corpus.txt', P.corp));
	const words = text.match(/[A-Za-z_][A-Za-z0-9_]{2,}/g);
	const cnt = new Map();
	for (const w of words) cnt.set(w, (cnt.get(w) || 0) + 1);
	const top = [...cnt.entries()]
		.sort((a, b) => b[1] - a[1] || (a[0] < b[0] ? -1 : 1))
		.slice(0, 3);
	const defs = [...text.matchAll(/^\s*(?:def|class)\s+([A-Za-z_]\w*)/gm)].map((m) => m[1]);
	const nums = text.match(/\b\d+\.\d+\b/g).length;
	const strs = text.match(/'([^'\\\n]{0,40})'/g).length;
	const sub = text.replace(/\s+/g, ' ');
	const ud = [...new Set(defs)].sort();
	out(
		'regex ' +
			words.length +
			' ' +
			cnt.size +
			' ' +
			top.map((t) => t.join('=')) +
			' ' +
			defs.length +
			' ' +
			h(ud.join('|')) +
			' ' +
			nums +
			' ' +
			strs +
			' ' +
			sub.length +
			' ' +
			h(sub)
	);
}

function tGraph() {
	const n = P.nodes,
		m = P.edges;
	const r = lcg(5);
	const adj = Array.from({ length: n }, () => []);
	for (let i = 0; i < m; i++) {
		const a = r() % n,
			b = r() % n,
			w = 1 + (r() % 100);
		adj[a].push([b, w]);
		adj[b].push([a, w]);
	}
	const dist = new Map([[0, 0]]);
	const heap = [[0, 0]];
	const less = (x, y) => x[0] < y[0] || (x[0] === y[0] && x[1] < y[1]);
	const push = (x) => {
		heap.push(x);
		let i = heap.length - 1;
		while (i > 0) {
			const p = (i - 1) >> 1;
			if (!less(heap[i], heap[p])) break;
			[heap[i], heap[p]] = [heap[p], heap[i]];
			i = p;
		}
	};
	const pop = () => {
		const top = heap[0];
		const last = heap.pop();
		if (heap.length) {
			heap[0] = last;
			let i = 0;
			for (;;) {
				const l = 2 * i + 1,
					rr = l + 1;
				let s = i;
				if (l < heap.length && less(heap[l], heap[s])) s = l;
				if (rr < heap.length && less(heap[rr], heap[s])) s = rr;
				if (s === i) break;
				[heap[s], heap[i]] = [heap[i], heap[s]];
				i = s;
			}
		}
		return top;
	};
	const done = new Set();
	while (heap.length) {
		const [d, u] = pop();
		if (done.has(u)) continue;
		done.add(u);
		for (const [v, w] of adj[u]) {
			const nd = d + w;
			if (!dist.has(v) || nd < dist.get(v)) {
				dist.set(v, nd);
				push([nd, v]);
			}
		}
	}
	let sum = 0,
		far = 0;
	for (const v of dist.values()) {
		sum += v;
		far = Math.max(far, v);
	}
	out('graph ' + dist.size + ' ' + sum + ' ' + far);
}

function tBig() {
	let a = 0n,
		b = 1n;
	for (let i = 0; i < P.fib; i++) [a, b] = [b, a + b];
	let f = 1n;
	for (let i = 1n; i <= BigInt(P.fac); i++) f *= i;
	out(
		'big ' +
			a.toString().length +
			' ' +
			h(a.toString()) +
			' ' +
			f.toString().length +
			' ' +
			h(f.toString()) +
			' ' +
			(a % 1000000007n)
	);
}

function tSort() {
	const r = lcg(9);
	const ta = new Float64Array(P.sortn);
	const ia = new Int32Array(P.sortn);
	for (let i = 0; i < P.sortn; i++) {
		ia[i] = r() | 0;
		ta[i] = (r() % 100000) / 3;
	}
	const arr = Array.from(ia);
	arr.sort((x, y) => x - y);
	ta.sort();
	let ck = 0;
	for (let i = 0; i < P.sortn; i += 997) ck = (Math.imul(ck, 31) + arr[i] + (ta[i] | 0)) | 0;
	out('sort ' + arr[0] + ' ' + arr[arr.length - 1] + ' ' + ta[P.sortn >> 1] + ' ' + ck);
}

mark('init');
tJson();
mark('json');
tRegex();
mark('regex');
tGraph();
mark('graph');
tBig();
tSort();
mark('done');
