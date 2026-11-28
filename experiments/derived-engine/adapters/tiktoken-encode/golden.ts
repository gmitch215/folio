// native golden for tiktoken-encode: an independent cl100k_base BPE in node. The pre-tokenizer is the
// cl100k pattern with \p{L} and \p{N} written as ASCII classes (the documents are ASCII only). The rank
// table is read from the package's encoder data (100256 ranks, checked: hello = 15339, " world" = 1917).
// run on paisley-park: node golden.ts (writes golden/<size>.json)
import { createHash } from 'node:crypto';
import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { lcg, vocab } from '../lib/js/gen.ts';

const here = dirname(fileURLToPath(import.meta.url));
// the i flag only changes letter classes, which are ASCII in both cases here, so it matches (?i:...)
const PAT =
	/'s|'t|'re|'ve|'m|'ll|'d|[^\r\nA-Za-z0-9]?[A-Za-z]+|[0-9]{1,3}| ?[^ \t\n\r\f\vA-Za-z0-9]+[\r\n]*|[ \t\n\r\f\v]*[\r\n]+|[ \t\n\r\f\v]+(?![^ \t\n\r\f\v])|[ \t\n\r\f\v]+/gi;

const src = join(
	process.env.DERIVED_ROOT!,
	'adapters-data',
	'tiktoken-encode',
	'pkg',
	'encoders',
	'cl100k_base.cjs'
);
const s = readFileSync(src, 'utf8');
const key = '"bpe_ranks":"';
const i = s.indexOf(key) + key.length;
const j = s.indexOf('"', i);
const entries = s.slice(i, j).split(' ').slice(2);
// ranks are keyed by the bytes of each piece, held as latin1 strings
const RANKS = new Map<string, number>();
entries.forEach((e, r) => RANKS.set(Buffer.from(e, 'base64').toString('latin1'), r));
if (RANKS.size !== 100256 || RANKS.get('hello') !== 15339 || RANKS.get(' world') !== 1917) {
	throw new Error('cl100k_base rank table does not match the checked values');
}

function bpe(piece: string): number[] {
	if (RANKS.has(piece)) return [RANKS.get(piece)!];
	let parts = [...piece];
	while (parts.length > 1) {
		let best: number | null = null;
		let at = -1;
		for (let k = 0; k < parts.length - 1; k++) {
			const r = RANKS.get(parts[k] + parts[k + 1]);
			if (r !== undefined && (best === null || r < best)) {
				best = r;
				at = k;
			}
		}
		if (best === null) break;
		parts = [...parts.slice(0, at), parts[at] + parts[at + 1], ...parts.slice(at + 2)];
	}
	return parts.map((p) => RANKS.get(p)!);
}

const wl = JSON.parse(readFileSync(join(here, 'workload.json'), 'utf8'));
for (const [size, p] of Object.entries(wl.sizes) as [string, { documents: number }][]) {
	const rng = lcg(1300);
	const words = vocab(rng, 256);
	const seps = [' ', ' ', ' ', ', ', '. ', '\n', ' - ', '! '];
	const lines: string[] = [];
	for (let d = 0; d < p.documents; d++) {
		let text = '';
		for (let w = 0; w < 60; w++) {
			let word = words[rng() % 256];
			const k = rng() % 8;
			if (k === 0) word = word[0].toUpperCase() + word.slice(1);
			if (k === 1) word += String(rng() % 1000);
			text += word + seps[rng() % 8];
		}
		const ids: number[] = [];
		for (const piece of text.match(PAT) ?? []) {
			ids.push(...bpe(Buffer.from(piece, 'utf8').toString('latin1')));
		}
		lines.push(`${d} ${ids.join(' ')}`);
	}
	const out = lines.join('\n') + '\n';
	const h = createHash('sha256').update(out).digest('hex');
	writeFileSync(
		join(here, 'golden', size + '.json'),
		JSON.stringify({ sha256: h, documents: p.documents })
	);
	console.log(size, h);
}
