import decode from '/app/decode.js';
import encode from '/app/encode.js';

const f = globalThis.folio;
const size = new URLSearchParams(location.search).get('size') ?? 's';
const COUNT = { s: 4, m: 12, l: 24 }[size];
const CHECK =
	'decoded size matches and mean absolute error stays under 4 levels on every image; the output lists each file sha256';
const pad = (i) => String(i).padStart(2, '0');

async function load(i) {
	const bmp = await createImageBitmap(await (await fetch(`/in/kodak/kodim${pad(i)}.png`)).blob());
	const ctx = new OffscreenCanvas(bmp.width, bmp.height).getContext('2d');
	ctx.drawImage(bmp, 0, 0);
	return ctx.getImageData(0, 0, bmp.width, bmp.height);
}

const mae = (a, b) => {
	let s = 0;
	for (let i = 0; i < a.length; i++) s += Math.abs(a[i] - b[i]);
	return s / a.length;
};

try {
	await encode(new ImageData(new Uint8ClampedArray(4 * 8 * 8).fill(255), 8, 8), { quality: 85 });
	await f.boundary('init');
	const images = [];
	let bytes = 0;
	for (let i = 1; i <= COUNT; i++) {
		const im = await load(i);
		bytes += im.data.byteLength;
		images.push(im);
	}
	await f.boundary('load', { ops: COUNT });
	let ok = true;
	const lines = [];
	for (const [n, src] of images.entries()) {
		const jpg = await encode(src, { quality: 85 });
		const back = await decode(jpg);
		const err = mae(src.data, back.data);
		const same = back.width === src.width && back.height === src.height && err < 4;
		ok &&= same;
		lines.push(
			`kodim${pad(n + 1)} ${src.width}x${src.height} jpeg ${jpg.byteLength} ${await f.sha(jpg)} decode ${back.width}x${back.height} mae ${err.toFixed(4)}`
		);
		await f.boundary(`enc${pad(n + 1)}`, { ops: n + 1 });
	}
	await f.output('txt', new TextEncoder().encode(lines.join('\n') + '\n'));
	await f.done({ ok, check: CHECK, metrics: { input_bytes: bytes } });
} catch (e) {
	console.error(String(e?.stack ?? e));
	await f.done({ ok: false, check: CHECK, metrics: {} });
}
