import decode from '/app/decode.js';
import encode from '/app/encode.js';

const f = globalThis.folio;
const size = new URLSearchParams(location.search).get('size') ?? 's';
const COUNT = { s: 4, m: 12, l: 24 }[size];
const CHECK = 'lossless webp round trip reproduces every source pixel and size';
const pad = (i) => String(i).padStart(2, '0');

async function load(i) {
	const bmp = await createImageBitmap(await (await fetch(`/in/kodak/kodim${pad(i)}.png`)).blob());
	const ctx = new OffscreenCanvas(bmp.width, bmp.height).getContext('2d');
	ctx.drawImage(bmp, 0, 0);
	return ctx.getImageData(0, 0, bmp.width, bmp.height);
}

try {
	await encode(new ImageData(new Uint8ClampedArray(4 * 8 * 8).fill(255), 8, 8), { lossless: 1 });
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
		const webp = await encode(src, { lossless: 1 });
		const back = await decode(webp);
		const same =
			back.width === src.width &&
			back.height === src.height &&
			(await f.sha(back.data.buffer)) === (await f.sha(src.data.buffer));
		ok &&= same;
		lines.push(
			`kodim${pad(n + 1)} ${src.width}x${src.height} webp ${webp.byteLength} ${await f.sha(webp)} roundtrip ${same}`
		);
		await f.boundary(`enc${pad(n + 1)}`, { ops: n + 1 });
	}
	const text = lines.join('\n') + '\n';
	await f.output('txt', new TextEncoder().encode(text));
	await f.done({ ok, check: CHECK, metrics: { input_bytes: bytes } });
} catch (e) {
	console.error(String(e?.stack ?? e));
	await f.done({ ok: false, check: CHECK, metrics: {} });
}
