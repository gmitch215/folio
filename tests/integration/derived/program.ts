export const pages = 16;
const PAGE = 65536;

function rng(seed: number): () => number {
	let s = seed >>> 0;
	return () => {
		s = (Math.imul(s, 1664525) + 1013904223) >>> 0;
		return s;
	};
}

// structured words with some zero pages, the shape a program's heap has
export function initialImage(): Uint8Array {
	const next = rng(7);
	const out = new Uint8Array(pages * PAGE);
	const view = new DataView(out.buffer);
	for (let p = 0; p < pages; p++) {
		if (p % 3 === 0) continue;
		for (let i = 0; i < PAGE / 8; i += 2)
			view.setBigUint64(p * PAGE + i * 8, BigInt(next() % 8000) << 2n, true);
	}
	return out;
}

// one epoch of writes: a counter and scattered edits, the same on the worker and in the reference
export function mutate(bytes: Uint8Array, epoch: number): void {
	const next = rng(epoch * 977);
	new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength).setUint32(8, epoch, true);
	for (let i = 0; i < 40; i++) bytes[next() % bytes.length] = next() >>> 24;
}
