// deterministic data from a seed; lib/py/gen.py mirrors it for the golden outputs
export function lcg(seed) {
	let x = seed >>> 0;
	return () => {
		x = (Math.imul(x, 1664525) + 1013904223) >>> 0;
		return x >>> 8;
	};
}

export function vocab(rng, n) {
	const out = [];
	for (let i = 0; i < n; i++) {
		let w = '';
		for (let j = 0, len = 3 + (rng() % 6); j < len; j++)
			w += String.fromCharCode(97 + (rng() % 26));
		out.push(w);
	}
	return out;
}

// bytes: data[i] = a[i % 4093] ^ b[i % 4099]; lib/py/gen.py mirrors it
export function tiled(n, seed = 1) {
	const rng = lcg(seed);
	const a = new Uint8Array(4093);
	const b = new Uint8Array(4099);
	for (let i = 0; i < a.length; i++) a[i] = rng() & 255;
	for (let i = 0; i < b.length; i++) b[i] = rng() & 255;
	const d = new Uint8Array(n);
	for (let i = 0, p = 0, q = 0; i < n; i++) {
		d[i] = a[p] ^ b[q];
		if (++p === 4093) p = 0;
		if (++q === 4099) q = 0;
	}
	return d;
}

// ascii text of exactly n bytes from a 256-word vocabulary; lib/py/gen.py mirrors it
export function corpus(n, seed = 7) {
	const rng = lcg(seed);
	const words = vocab(rng, 256);
	const parts = [];
	let len = 0;
	while (len < n) {
		const w = words[rng() % 256];
		parts.push(w);
		len += w.length + 1;
	}
	return Buffer.from(parts.join(' ').slice(0, n));
}
