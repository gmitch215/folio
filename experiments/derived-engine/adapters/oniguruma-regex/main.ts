import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { Capture } from '/a/lib/js/capture.ts';
import { corpus } from '/a/lib/js/gen.ts';

const here = new URL('.', import.meta.url).pathname;
const pkg = '/d/oniguruma-regex/pkg';
const cap = await Capture.fromArgs({
	adapter: 'oniguruma-regex',
	family: 'oniguruma',
	domain: 'dev-tools',
	provenance: 'npm',
	modulePath: `${pkg}/release/onig.wasm`,
	shipModule: true,
	notes: 'vscode-oniguruma 2.0.1 onig.wasm'
});
const P = JSON.parse(readFileSync(here + 'params.json', 'utf8'))[cap.meta.size];
const onig = createRequire(import.meta.url)(`${pkg}/release/main.js`);
await onig.loadWASM(readFileSync(`${pkg}/release/onig.wasm`).buffer);
cap.boundary('init');
const text = corpus(P.bytes).toString('latin1');
const patterns = [
	String.raw`\b[a-c][a-z]{2}\b`,
	String.raw`(\w)\1`,
	String.raw`x[a-z]+q`,
	String.raw`\b(?:ab|cd)\w*e\b`
];
const scanners = patterns.map((p) => new onig.OnigScanner([p]));
const str = new onig.OnigString(text);
cap.boundary('load', { ops: patterns.length });

const counts = [];
for (const sc of scanners) {
	let n = 0;
	let pos = 0;
	for (;;) {
		const m = sc.findNextMatchSync(str, pos);
		if (!m) break;
		n++;
		const c = m.captureIndices[0];
		pos = c.end > c.start ? c.end : c.end + 1;
	}
	counts.push(n);
}
cap.boundary('scan', { ops: counts.reduce((a, b) => a + b, 0) });
str.dispose();
scanners.forEach((s) => s.dispose());
cap.boundary('done', { ops: counts.reduce((a, b) => a + b, 0), last: true });

const correctness = cap.compare(
	counts.join(','),
	here,
	'match counts of four oniguruma patterns equal python3 re counts on the same text'
);
cap.finish({
	correctness,
	metrics: { input_bytes: P.bytes, ops: counts.reduce((a, b) => a + b, 0) }
});
