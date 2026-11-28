import * as hb from '/app/dist/index.mjs';

const f = globalThis.folio;
const size = new URLSearchParams(location.search).get('size') ?? 's';
const LINES = { s: 200, m: 1000, l: 4000 }[size];
const CHECK =
	'no line shapes to the .notdef glyph and no line has more glyphs than input codepoints; the output lists every line glyph ids and advances';
const WORDS = (
	'office waffle fluffy affine fjord quartz vex jumps brown fox lazy dog river light ' +
	'typeset glyph ligature kerning shaping offset cluster paragraph margin column ink serif ' +
	'baseline ascender descender stroke curve ffi ffl fl fi tt oo ee ll pp ss'
).split(' ');

let seed = 777;
const rnd = () => {
	seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
	return seed / 4294967296;
};

try {
	await f.boundary('init');
	const blob = new hb.Blob(
		await (await fetch('/app/fonts-dejavu/ttf/DejaVuSans.ttf')).arrayBuffer()
	);
	const font = new hb.Font(new hb.Face(blob));
	await f.boundary('font');
	let ok = true;
	let input = 0;
	const out = [];
	for (let i = 0; i < LINES; i++) {
		const n = 6 + Math.floor(rnd() * 5);
		const text = Array.from({ length: n }, () => WORDS[Math.floor(rnd() * WORDS.length)]).join(
			' '
		);
		input += text.length;
		const buf = new hb.Buffer();
		buf.addText(text);
		buf.guessSegmentProperties();
		hb.shape(font, buf);
		const ids = buf.getGlyphInfos().map((g) => g.codepoint);
		const adv = buf.getGlyphPositions().map((p) => p.xAdvance);
		ok &&= ids.length >= 1 && !ids.includes(0) && ids.length <= text.length;
		out.push(`${i} ${ids.join(',')} ${adv.join(',')}`);
		if ((i + 1) % 50 === 0)
			await f.boundary(`l${String(i + 1).padStart(4, '0')}`, { ops: i + 1 });
	}
	await f.output('txt', new TextEncoder().encode(out.join('\n') + '\n'));
	await f.done({ ok, check: CHECK, metrics: { input_bytes: input } });
} catch (e) {
	console.error(String(e?.stack ?? e));
	await f.done({ ok: false, check: CHECK, metrics: {} });
}
