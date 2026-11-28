let x = 31;
const m = new Map();
const s = new Set();
for (let i = 0; i < %N%; i++) {
	x = (Math.imul(x, 1664525) + 1013904223) >>> 0;
	const k = (x >>> 8) % 50000;
	m.set(k, (m.get(k) || 0) + 1);
	s.add(k * 7 % 65536);
}
let best = 0, bk = -1;
for (const [k, v] of m) if (v > best || (v === best && k < bk)) { best = v; bk = k; }
m.size + '|' + s.size + '|' + bk + ':' + best;
