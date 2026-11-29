import { readFileSync } from 'node:fs';
import { zstdCompressSync } from 'node:zlib';
import { codecPageBytes, createPageCodec } from '../../src/derived/codec.ts';
import { moduleImage } from '../../src/derived/module-image.ts';
import { priceImage, type ImagePrice } from '../../src/derived/price.ts';

const usage = `usage: node scripts/research/derived.ts price [--module module.wasm] [--json] image.mem...

Prices a chain of raw linear-memory images, in order, each against the one before it. Reports, per
image and in total, the bytes of: raw pages, 4 KiB page-hash checkpoints (changed pages whole, and
zstd level 1), and the derived codec coded alone and against the previous image. Ratios are raw
bytes over coded bytes.`;

interface Row {
	image: string;
	raw: number;
	pageHash: number;
	pageHashZstd: number;
	standalone: number;
	incremental: number;
	zeroPages: number;
	unchangedPages: number;
	members: ImagePrice['incrementalMembers'];
}

function baselines(image: Uint8Array, parent: Uint8Array | undefined) {
	let whole = 0;
	let zstd = 0;
	const pages = Math.floor(image.length / codecPageBytes);
	for (let i = 0; i < pages; i++) {
		const page = image.subarray(i * codecPageBytes, (i + 1) * codecPageBytes);
		const par =
			parent && (i + 1) * codecPageBytes <= parent.length
				? parent.subarray(i * codecPageBytes, (i + 1) * codecPageBytes)
				: undefined;
		if (par && Buffer.compare(page, par) === 0) continue;
		whole += codecPageBytes;
		zstd += zstdCompressSync(page, { params: { 100: 1 } }).length;
	}
	return { whole, zstd };
}

function price(files: string[], moduleFile: string | undefined): Row[] {
	const codec = createPageCodec();
	const module = moduleFile ? moduleImage(readFileSync(moduleFile)).image : undefined;
	const rows: Row[] = [];
	let previous: Uint8Array | undefined;
	for (const file of files) {
		const image = readFileSync(file);
		const p = priceImage(image, previous, { codec, module });
		const b = baselines(image, previous);
		rows.push({
			image: file,
			raw: p.rawBytes,
			pageHash: b.whole,
			pageHashZstd: b.zstd,
			standalone: p.standaloneBytes,
			incremental: p.incrementalBytes,
			zeroPages: p.zeroPages,
			unchangedPages: p.unchangedPages,
			members: p.incrementalMembers
		});
		previous = image;
	}
	return rows;
}

const ratio = (raw: number, coded: number) => (coded > 0 ? (raw / coded).toFixed(2) : 'n/a');

if (import.meta.main) {
	const args = process.argv.slice(2);
	if (args[0] !== 'price' || args.length < 2) {
		console.error(usage);
		process.exit(2);
	}
	const files: string[] = [];
	let moduleFile: string | undefined;
	let json = false;
	for (let i = 1; i < args.length; i++) {
		if (args[i] === '--module') moduleFile = args[++i];
		else if (args[i] === '--json') json = true;
		else files.push(args[i]!);
	}
	const rows = price(files, moduleFile);
	const total = rows.reduce(
		(t, r) => ({
			raw: t.raw + r.raw,
			pageHash: t.pageHash + r.pageHash,
			pageHashZstd: t.pageHashZstd + r.pageHashZstd,
			standalone: t.standalone + r.standalone,
			incremental: t.incremental + r.incremental
		}),
		{ raw: 0, pageHash: 0, pageHashZstd: 0, standalone: 0, incremental: 0 }
	);
	if (json) console.log(JSON.stringify({ rows, total }, null, '\t'));
	else {
		console.log(
			'| image | raw MiB | page-hash | page-hash + zstd-1 | derived alone | derived incremental |'
		);
		console.log('| --- | --- | --- | --- | --- | --- |');
		for (const r of rows)
			console.log(
				`| ${r.image} | ${(r.raw / 1048576).toFixed(1)} | ${ratio(r.raw, r.pageHash)}x | ${ratio(r.raw, r.pageHashZstd)}x | ${ratio(r.raw, r.standalone)}x | ${ratio(r.raw, r.incremental)}x |`
			);
		console.log(
			`| total | ${(total.raw / 1048576).toFixed(1)} | ${ratio(total.raw, total.pageHash)}x | ${ratio(total.raw, total.pageHashZstd)}x | ${ratio(total.raw, total.standalone)}x | ${ratio(total.raw, total.incremental)}x |`
		);
	}
}
