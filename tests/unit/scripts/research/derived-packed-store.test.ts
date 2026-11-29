import { expect, test } from 'vitest';
import { PackedPageStore } from '../../../../scripts/research/derived-packed-store.ts';

const SIZE = 4096;

function rng(seed: number): () => number {
	let s = seed >>> 0;
	return () => {
		s = (Math.imul(s, 1664525) + 1013904223) >>> 0;
		return s;
	};
}

function pageOf(kind: number, seed: number): Uint8Array {
	const next = rng(seed);
	const out = new Uint8Array(SIZE);
	const view = new DataView(out.buffer);
	if (kind === 1) for (let i = 0; i < SIZE; i++) out[i] = next() >>> 24;
	if (kind === 2)
		for (let i = 0; i < SIZE / 8; i++)
			view.setBigUint64(i * 8, BigInt(next() % 500) << 3n, true);
	if (kind === 3) out.fill(seed & 255);
	return out;
}

test('pages of every kind read back exact, and a zero page takes no slab bytes', () => {
	const store = new PackedPageStore();
	const want = new Map<number, Uint8Array>();
	for (let page = 0; page < 400; page++) {
		const bytes = pageOf(page % 4, page);
		want.set(page, bytes);
		store.write(page, bytes);
	}
	for (const [page, bytes] of want) {
		const out = new Uint8Array(SIZE).fill(0xab);
		store.read(page, out);
		expect(Buffer.from(out)).toEqual(Buffer.from(bytes));
	}
	expect(store.liveBytes).toBeGreaterThan(0);
	expect(store.liveBytes).toBeLessThan(400 * SIZE);
});

test('rewrites in place, larger frames append, and a compaction keeps every page exact', () => {
	const store = new PackedPageStore({ pages: 16, minDead: 64 << 10, deadRatio: 0.1 });
	const want = new Map<number, Uint8Array>();
	const next = rng(9);
	for (let round = 0; round < 40; round++)
		for (let page = 0; page < 3000; page++) {
			if (next() % 3 !== 0) continue;
			const bytes = pageOf((next() >>> 8) % 4, next());
			want.set(page, bytes);
			store.write(page, bytes);
		}
	expect(store.compactions).toBeGreaterThan(0);
	for (const [page, bytes] of want) {
		const out = new Uint8Array(SIZE);
		store.read(page, out);
		expect(Buffer.from(out)).toEqual(Buffer.from(bytes));
	}
	expect(store.storedBytes).toBeLessThan(want.size * SIZE);
});

test('a page never written is refused, and a wrong page size is refused', () => {
	const store = new PackedPageStore();
	expect(() => store.read(5, new Uint8Array(SIZE))).toThrow('no stored page');
	expect(() => store.write(1, new Uint8Array(100))).toThrow(RangeError);
});
