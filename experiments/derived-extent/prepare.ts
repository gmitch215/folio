import { createHash } from 'node:crypto';
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { createPageCodec } from '../../src/derived/codec.ts';
import { applyExtent, planExtent, type DlmallocFacts } from '../../src/derived/extent.ts';
import { blockBytes, encodeDerived } from '../../src/derived/image.ts';

// node experiments/derived-extent/prepare.ts image.mem manifest.json outdir
const [imagePath, manifestPath, outDir] = process.argv.slice(2);
if (!imagePath || !manifestPath || !outDir)
	throw new Error('usage: prepare.ts image.mem manifest.json outdir');

const manifest = JSON.parse(readFileSync(manifestPath, 'utf8')) as {
	brk: number;
	layout: Record<string, number>;
};
const layout = manifest.layout;
const facts: DlmallocFacts = {
	mstate: layout.mstate!,
	offTop: layout.off_top!,
	offTopsize: layout.off_topsize!,
	offSeg: layout.off_seg!,
	sizeofMstate: layout.sizeof_mstate!,
	heapBase: layout.heap_base!,
	brk: manifest.brk,
	dataEnd: layout.data_end!,
	stackHigh: layout.stack_hi!
};

const image = new Uint8Array(readFileSync(imagePath));
const plan = planExtent(image, facts);
const extent = applyExtent(image, plan);
const codec = createPageCodec();

function pack(bytes: Uint8Array): Uint8Array {
	const pages = bytes.length / blockBytes;
	const blocks: Uint8Array[] = [];
	for (let i = 0; i < pages; i++)
		blocks.push(
			encodeDerived(codec, bytes.subarray(i * blockBytes, (i + 1) * blockBytes), { index: i })
		);
	const total = 4 + pages * 4 + blocks.reduce((n, b) => n + b.length, 0);
	const out = new Uint8Array(total);
	const view = new DataView(out.buffer);
	view.setUint32(0, pages, true);
	let at = 4 + pages * 4;
	blocks.forEach((b, i) => {
		view.setUint32(4 + i * 4, b.length, true);
		out.set(b, at);
		at += b.length;
	});
	return out;
}

const sha = (bytes: Uint8Array) => createHash('sha256').update(bytes).digest('hex');
mkdirSync(outDir, { recursive: true });
const full = pack(image);
const small = pack(extent);
writeFileSync(`${outDir}/full.blocks`, full);
writeFileSync(`${outDir}/extent.blocks`, small);
const meta = {
	source: { memoryBytes: image.length, sha256: sha(image), moduleSha256: undefined },
	fullPages: image.length / blockBytes,
	extentPages: plan.targetPages,
	reductionBytes: plan.reduction,
	fullSha256: sha(image),
	extentSha256: sha(extent),
	fullBlocksBytes: full.length,
	extentBlocksBytes: small.length,
	patches: plan.patches,
	checks: plan.checks
};
writeFileSync(`${outDir}/meta.json`, `${JSON.stringify(meta, null, '\t')}\n`);
console.log(JSON.stringify({ ...meta, patches: meta.patches.length }));
