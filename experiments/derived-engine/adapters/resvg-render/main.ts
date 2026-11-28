import { readFileSync } from 'node:fs';
import { createRequire } from 'node:module';
import { Capture } from '/a/lib/js/capture.ts';
import { lcg } from '/a/lib/js/gen.ts';

const here = new URL('.', import.meta.url).pathname;
const dist = '/d/resvg-render/pkg';
const cap = await Capture.fromArgs({
	adapter: 'resvg-render',
	family: 'resvg',
	domain: 'graphics',
	provenance: 'npm',
	modulePath: `${dist}/index_bg.wasm`
});
const wl = JSON.parse(readFileSync(here + 'workload.json', 'utf8'));
const { width: W, height: H, rects: n } = wl.sizes[cap.meta.size];

const { Resvg, initWasm } = createRequire(import.meta.url)(`${dist}/index.js`);
await initWasm(readFileSync(`${dist}/index_bg.wasm`));
cap.boundary('init');

// opaque, integer-aligned rectangles painted in order; the golden paints the same list with python
const rng = lcg(900);
const rects = [];
for (let i = 0; i < n; i++) {
	const w = 1 + (rng() % 64);
	const h = 1 + (rng() % 64);
	const x = rng() % (W - w);
	const y = rng() % (H - h);
	const r = rng() % 256;
	const g = rng() % 256;
	const b = rng() % 256;
	rects.push([x, y, w, h, r, g, b]);
}
const svg =
	`<svg xmlns="http://www.w3.org/2000/svg" width="${W}" height="${H}" viewBox="0 0 ${W} ${H}">` +
	rects
		.map(
			([x, y, w, h, r, g, b]) =>
				`<rect x="${x}" y="${y}" width="${w}" height="${h}" fill="rgb(${r},${g},${b})"/>`
		)
		.join('') +
	'</svg>';
cap.boundary('build', { ops: n });

const img = new Resvg(svg).render();
const px = img.pixels;
cap.boundary('render', { ops: n });

const output = Buffer.from(px.buffer, px.byteOffset, px.byteLength);
const correctness = cap.compare(
	output,
	here,
	'RGBA pixels of the rendered svg equal the golden painted by python3 from the same rectangle list',
	'rgba'
);
img.free?.();
cap.boundary('done', { ops: n, last: true });
cap.finish({ correctness, metrics: { input_bytes: svg.length, ops: n } });
