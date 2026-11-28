// native golden for pyodide-sympy: closed forms and exact rational arithmetic
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { canon, sha } from '../lib/js/canon.ts';
import { lcg } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));

const gcd = (a: bigint, b: bigint): bigint => {
	a = a < 0n ? -a : a;
	b = b < 0n ? -b : b;
	while (b) [a, b] = [b, a % b];
	return a;
};

// exact rational, like python's fractions.Fraction (str gives "p/q", or "p" when q is 1)
class Frac {
	readonly n: bigint;
	readonly d: bigint;
	constructor(n: bigint, d: bigint = 1n) {
		if (d === 0n) throw new Error('zero denominator');
		const g = gcd(n, d) || 1n;
		const s = d < 0n ? -1n : 1n;
		this.n = (s * n) / g;
		this.d = (s * d) / g;
	}
	add(o: Frac) {
		return new Frac(this.n * o.d + o.n * this.d, this.d * o.d);
	}
	sub(o: Frac) {
		return new Frac(this.n * o.d - o.n * this.d, this.d * o.d);
	}
	mul(o: Frac) {
		return new Frac(this.n * o.n, this.d * o.d);
	}
	div(o: Frac) {
		return new Frac(this.n * o.d, this.d * o.n);
	}
	pow(k: number) {
		let r = new Frac(1n);
		for (let i = 0; i < k; i++) r = r.mul(this);
		return r;
	}
	toString() {
		return this.d === 1n ? String(this.n) : `${this.n}/${this.d}`;
	}
}

const phi = (n: number) => {
	let c = 0;
	for (let a = 1; a <= n; a++) if (gcd(BigInt(a), BigInt(n)) === 1n) c++;
	return c;
};
const comb = (k: number, j: number) => {
	let r = 1n;
	for (let i = 1; i <= j; i++) r = (r * BigInt(k - j + i)) / BigInt(i);
	return r;
};

function det(M: Frac[][]): Frac {
	const n = M.length;
	M = M.map((row) => row.slice());
	let d = new Frac(1n);
	for (let c = 0; c < n; c++) {
		let p = c;
		while (M[p][c].n === 0n) p++;
		if (p !== c) {
			[M[c], M[p]] = [M[p], M[c]];
			d = new Frac(-d.n, d.d);
		}
		d = d.mul(M[c][c]);
		for (let r = c + 1; r < n; r++) {
			const f = M[r][c].div(M[c][c]);
			for (let k = c; k < n; k++) M[r][k] = M[r][k].sub(f.mul(M[c][k]));
		}
	}
	return d;
}

const params = JSON.parse(readFileSync(join(here, 'params.json'), 'utf8'));
for (const [size, P] of Object.entries(params) as [
	string,
	{ k: number; nf: number; hil: number; ncoef: number; m: number }
][]) {
	const { k, nf, hil, ncoef, m } = P;
	const res: Record<string, any> = {
		expand: {
			terms: k + 1,
			digest: sha(Array.from({ length: k + 1 }, (_, j) => String(comb(k, j))).join(','))
		}
	};
	const divs = Array.from({ length: nf }, (_, i) => i + 1).filter((d) => nf % d === 0);
	res.factor = {
		content: 1,
		degrees: divs.map(phi).sort((a, b) => a - b),
		multiplicities: divs.map(() => 1)
	};
	res.det = det(
		Array.from({ length: hil }, (_, a) =>
			Array.from({ length: hil }, (_, b) => new Frac(1n, BigInt(a + b + 1)))
		)
	).toString();
	const r = lcg(3);
	const coef = Array.from({ length: ncoef }, () => (r() % 21) - 10);
	const prim = (v: number) =>
		coef.reduce(
			(acc, c, j) =>
				acc.add(new Frac(BigInt(c), BigInt(j + 1)).mul(new Frac(BigInt(v)).pow(j + 1))),
			new Frac(0n)
		);
	const nn = 1000000n;
	res.integrate = {
		unit: prim(1).sub(prim(0)).toString(),
		span: prim(2).sub(prim(-1)).toString(),
		squares: (nn * (nn + 1n) * (2n * nn + 1n)) / 6n
	};
	lcg(17);
	const xs = Array.from({ length: m }, (_, j) => ((j * 5) % 11) - 5);
	res.solve = { x: xs.map(String), match: true };
	res.simplify = { cancel: true, trig: true, binom: true };
	writeFileSync(join(here, 'golden', size + '.json'), JSON.stringify({ result: canon(res) }));
	console.log(size, 'done');
}
