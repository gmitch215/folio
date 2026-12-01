// Seeded page corpus shared by the golden v1 fixture and the v2 codec tests. Pages are rebuilt from
// their case id, so the fixture stores frames, not pages.

export const corpusPageBytes = 4096;

export type CorpusKind =
	| 'zero'
	| 'constant'
	| 'sorted'
	| 'pointer'
	| 'random'
	| 'text'
	| 'module-edit'
	| 'parent-edit'
	| 'parent-small'
	| 'quadratic'
	| 'rotated'
	| 'small-words';

export interface CorpusCase {
	id: number;
	kind: CorpusKind;
	index: number;
	page: Uint8Array;
	parent?: Uint8Array;
	module?: Uint8Array;
}

const kinds: CorpusKind[] = [
	'zero',
	'constant',
	'sorted',
	'pointer',
	'random',
	'text',
	'module-edit',
	'parent-edit',
	'parent-small',
	'quadratic',
	'rotated',
	'small-words'
];

/** A 32-bit xorshift generator; the same seed always gives the same sequence. */
export function rng(seed: number): () => number {
	let s = (seed ^ 0x9e3779b9) >>> 0 || 1;
	return () => {
		s ^= s << 13;
		s >>>= 0;
		s ^= s >>> 17;
		s ^= s << 5;
		s >>>= 0;
		return s;
	};
}

function randomPage(next: () => number): Uint8Array {
	const page = new Uint8Array(corpusPageBytes);
	for (let i = 0; i < page.length; i++) page[i] = next() & 0xff;
	return page;
}

function textPage(next: () => number): Uint8Array {
	const phrase = new TextEncoder().encode('the quick brown fox jumps over the lazy dog; ');
	const page = new Uint8Array(corpusPageBytes);
	const at = next() % phrase.length;
	for (let i = 0; i < page.length; i++) page[i] = phrase[(i + at) % phrase.length]!;
	for (let i = 0; i < page.length; i += 1 + (next() % 97)) page[i] = next() & 0xff;
	return page;
}

function sortedWords(next: () => number): Uint8Array {
	const page = new Uint8Array(corpusPageBytes);
	const view = new DataView(page.buffer);
	let v = next() & 0xfffff;
	for (let i = 0; i < corpusPageBytes / 4; i++) {
		view.setUint32(i * 4, v >>> 0, true);
		v += 1 + (next() % 300);
	}
	return page;
}

function pointerWords(next: () => number): Uint8Array {
	const page = new Uint8Array(corpusPageBytes);
	const view = new DataView(page.buffer);
	const base = 0x00007f0000000000n;
	for (let i = 0; i < corpusPageBytes / 8; i++) {
		const offset = BigInt((next() % 4096) * 16);
		view.setBigUint64(i * 8, base + offset, true);
	}
	return page;
}

function editInto(source: Uint8Array, next: () => number, edits: number): Uint8Array {
	const page = source.slice();
	for (let e = 0; e < edits; e++) page[next() % corpusPageBytes] = next() & 0xff;
	return page;
}

/** Adds a small signed step to about a quarter of the bytes. */
function smallSteps(source: Uint8Array, next: () => number): Uint8Array {
	const page = source.slice();
	for (let i = 0; i < page.length; i++) {
		if (next() % 4 === 0) page[i] = (page[i]! + ((next() % 7) - 3)) & 0xff;
	}
	return page;
}

function quadraticWords(next: () => number): Uint8Array {
	const page = new Uint8Array(corpusPageBytes);
	const view = new DataView(page.buffer);
	const a = 1 + (next() % 5);
	const b = next() % 1000;
	const c = next() % 100000;
	for (let i = 0; i < corpusPageBytes / 4; i++) {
		view.setUint32(i * 4, (a * i * i + b * i + c) >>> 0, true);
	}
	return page;
}

function smallWords(next: () => number): Uint8Array {
	const page = new Uint8Array(corpusPageBytes);
	const view = new DataView(page.buffer);
	for (let i = 0; i < corpusPageBytes / 4; i++) view.setUint32(i * 4, next() % 4096, true);
	return page;
}

function rotate(source: Uint8Array, by: number): Uint8Array {
	const page = new Uint8Array(corpusPageBytes);
	page.set(source.subarray(by), 0);
	page.set(source.subarray(0, by), corpusPageBytes - by);
	return page;
}

/**
 * Case `id` of the corpus. The kind cycles through twelve shapes; the parent and module are
 * drawn from the same seed so a case never depends on another.
 */
export function corpusCase(id: number): CorpusCase {
	const kind = kinds[id % kinds.length]!;
	const next = rng(id * 2654435761 + 1);
	const index = (next() % 4096) >>> 0;
	const base = randomPage(next);
	switch (kind) {
		case 'zero':
			return { id, kind, index, page: new Uint8Array(corpusPageBytes) };
		case 'constant':
			return { id, kind, index, page: new Uint8Array(corpusPageBytes).fill(next() & 0xff) };
		case 'sorted':
			return { id, kind, index, page: sortedWords(next) };
		case 'pointer':
			return { id, kind, index, page: pointerWords(next) };
		case 'random':
			return { id, kind, index, page: base };
		case 'text':
			return { id, kind, index, page: textPage(next) };
		case 'module-edit':
			return { id, kind, index, page: editInto(base, next, 1 + (next() % 40)), module: base };
		case 'parent-edit':
			return {
				id,
				kind,
				index,
				page: editInto(base, next, 1 + (next() % 30)),
				parent: base
			};
		case 'parent-small':
			return { id, kind, index, page: smallSteps(base, next), parent: base };
		case 'quadratic':
			return { id, kind, index, page: quadraticWords(next) };
		case 'rotated':
			return { id, kind, index, page: rotate(base, 1 + (next() % 4094)), parent: base };
		case 'small-words':
			return { id, kind, index, page: smallWords(next) };
	}
}

/** The first `count` cases of the corpus. */
export function corpus(count: number): CorpusCase[] {
	return Array.from({ length: count }, (_, i) => corpusCase(i));
}
