// mt19937 with the same seeding, random() and randrange() as cpython's random.Random, so the
// generated corpora stay byte-identical to the ones the goldens were made from.
const N = 624;
const M = 397;

export class PyRandom {
	private mt = new Uint32Array(N);
	private mti = N + 1;

	constructor(seed: number) {
		this.seedByArray([seed]);
	}

	private initGenrand(s: number) {
		this.mt[0] = s >>> 0;
		for (let i = 1; i < N; i++) {
			const p = this.mt[i - 1] ^ (this.mt[i - 1] >>> 30);
			this.mt[i] = (Math.imul(1812433253, p) + i) >>> 0;
		}
		this.mti = N;
	}

	private seedByArray(key: number[]) {
		this.initGenrand(19650218);
		const mt = this.mt;
		let i = 1;
		let j = 0;
		for (let k = Math.max(N, key.length); k; k--) {
			const p = mt[i - 1] ^ (mt[i - 1] >>> 30);
			mt[i] = ((mt[i] ^ Math.imul(p, 1664525)) + key[j] + j) >>> 0;
			i++;
			j++;
			if (i >= N) {
				mt[0] = mt[N - 1];
				i = 1;
			}
			if (j >= key.length) j = 0;
		}
		for (let k = N - 1; k; k--) {
			const p = mt[i - 1] ^ (mt[i - 1] >>> 30);
			mt[i] = ((mt[i] ^ Math.imul(p, 1566083941)) - i) >>> 0;
			i++;
			if (i >= N) {
				mt[0] = mt[N - 1];
				i = 1;
			}
		}
		mt[0] = 0x80000000;
	}

	private nextU32(): number {
		const mt = this.mt;
		if (this.mti >= N) {
			let kk = 0;
			let y: number;
			for (; kk < N - M; kk++) {
				y = (mt[kk] & 0x80000000) | (mt[kk + 1] & 0x7fffffff);
				mt[kk] = mt[kk + M] ^ (y >>> 1) ^ (y & 1 ? 0x9908b0df : 0);
			}
			for (; kk < N - 1; kk++) {
				y = (mt[kk] & 0x80000000) | (mt[kk + 1] & 0x7fffffff);
				mt[kk] = mt[kk + (M - N)] ^ (y >>> 1) ^ (y & 1 ? 0x9908b0df : 0);
			}
			y = (mt[N - 1] & 0x80000000) | (mt[0] & 0x7fffffff);
			mt[N - 1] = mt[M - 1] ^ (y >>> 1) ^ (y & 1 ? 0x9908b0df : 0);
			this.mti = 0;
		}
		let y = mt[this.mti++];
		y ^= y >>> 11;
		y ^= (y << 7) & 0x9d2c5680;
		y ^= (y << 15) & 0xefc60000;
		y ^= y >>> 18;
		return y >>> 0;
	}

	random(): number {
		const a = this.nextU32() >>> 5;
		const b = this.nextU32() >>> 6;
		return (a * 67108864 + b) / 9007199254740992;
	}

	getrandbits(k: number): number {
		return this.nextU32() >>> (32 - k);
	}

	private randbelow(n: number): number {
		const k = n.toString(2).length;
		let r = this.getrandbits(k);
		while (r >= n) r = this.getrandbits(k);
		return r;
	}

	randrange(start: number, stop?: number): number {
		if (stop === undefined) return this.randbelow(start);
		return start + this.randbelow(stop - start);
	}

	choice<T>(seq: readonly T[]): T {
		return seq[this.randbelow(seq.length)];
	}
}
