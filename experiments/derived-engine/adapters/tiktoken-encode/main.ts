import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { Capture } from '/a/lib/js/capture.ts';
import { lcg, vocab } from '/a/lib/js/gen.ts';

const here = new URL('.', import.meta.url).pathname;
const dist = '/d/tiktoken-encode/pkg';
const cap = await Capture.fromArgs({
	adapter: 'tiktoken-encode',
	family: 'tiktoken',
	domain: 'text',
	provenance: 'npm',
	modulePath: `${dist}/tiktoken_bg.wasm`,
	shipModule: true
});
const wl = JSON.parse(readFileSync(here + 'workload.json', 'utf8'));
const { documents: D } = wl.sizes[cap.meta.size];

const { get_encoding } = createRequire(import.meta.url)(`${dist}/tiktoken.cjs`);
const enc = get_encoding('cl100k_base');
cap.boundary('init');

// ascii documents of 60 words from a 256-word vocabulary, with digits, case and punctuation
const rng = lcg(1300);
const words = vocab(rng, 256);
const seps = [' ', ' ', ' ', ', ', '. ', '\n', ' - ', '! '];
const docs = [];
for (let d = 0; d < D; d++) {
	let text = '';
	for (let w = 0; w < 60; w++) {
		let word = words[rng() % 256];
		const k = rng() % 8;
		if (k === 0) word = word[0].toUpperCase() + word.slice(1);
		if (k === 1) word += String(rng() % 1000);
		text += word + seps[rng() % 8];
	}
	docs.push(text);
}
cap.boundary('generate', { ops: D });

let roundTrip = true;
const lines = [];
const encodeDoc = (d) => {
	const ids = enc.encode(docs[d]);
	if (new TextDecoder().decode(enc.decode(ids)) !== docs[d]) roundTrip = false;
	lines.push(`${d} ${Array.from(ids).join(' ')}`);
};
const half = Math.floor(D / 2);
for (let d = 0; d < half; d++) encodeDoc(d);
cap.boundary('encode_a', { ops: half });
for (let d = half; d < D; d++) encodeDoc(d);
cap.boundary('encode_b', { ops: D - half });

const output = lines.join('\n') + '\n';
cap.boundary('done', { ops: D, last: true });

const correctness = cap.compare(
	output,
	here,
	'cl100k_base token ids of every document equal the golden from an independent python3 BPE over the same rank table',
	'txt'
);
correctness.ok = correctness.ok && roundTrip;
enc.free?.();
cap.finish({
	correctness,
	metrics: { input_bytes: docs.reduce((a, t) => a + t.length, 0), ops: D }
});
