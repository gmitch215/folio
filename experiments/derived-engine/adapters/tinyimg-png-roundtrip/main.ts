// tinyimg workload: decode each PNG, encode it again losslessly, decode the output
import { readFileSync } from 'node:fs';
import { Capture, sha256 } from '/a/lib/js/capture.ts';

const here = new URL('.', import.meta.url).pathname;
const SIZES = {
	s: ['drupflare.png', 'winter_forest.png', 'steam.png'],
	m: ['drupflare.png', 'winter_forest.png', 'steam.png', 'forest.png', 'lil_bit.png']
};
const size = process.argv.includes('--size')
	? process.argv[process.argv.indexOf('--size') + 1]
	: 's';
const data = '/d/tinyimg-png-roundtrip';
const cap = await Capture.fromArgs({
	adapter: 'tinyimg-png-roundtrip',
	family: 'tinyimg',
	domain: 'images',
	provenance: 'production',
	modulePath: `${data}/dist/tinyimg.wasm`,
	shipModule: true,
	notes: 'tinyimg 1.2.0 dist (the module the package ships); PNG fixtures from tests/fixtures; the check decodes its own lossless PNG output and compares pixels with a node PNG reader'
});
const { TinyImgModule, Image } = await import(`${data}/dist/index.js`);
const tiny = await TinyImgModule.loadBytes(readFileSync(cap.meta.modulePath));
cap.boundary('init');

let text = '';
let bytesIn = 0;
for (const f of SIZES[size]) {
	const src = readFileSync(`${data}/inputs/${f}`);
	bytesIn += src.length;
	const enc = await (await Image.open(tiny, src)).bytes('png', { lossless: true });
	const back = await tiny.decode(enc);
	text += `${f} ${back.width} ${back.height} ${back.channels} ${sha256(back.pixels)}\n`;
	cap.boundary('img-' + f.replace(/\.png$/, ''), { ops: bytesIn });
}
cap.boundary('done', { ops: bytesIn });

const correctness = cap.compare(
	text,
	here,
	"pixels of tinyimg's lossless PNG output equal the pixels of the source PNG as read by a node PNG reader",
	'txt'
);
cap.finish({ correctness, metrics: { input_bytes: bytesIn, ops: SIZES[size].length } });
