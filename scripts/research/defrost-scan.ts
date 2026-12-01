// Times the defrost scan (hash every live page, compare with the image) and the scan plus copy.
// Usage: node scripts/research/defrost-scan.ts <out.jsonl> <out.md>
import { writeFileSync } from 'node:fs';
import { cpus, loadavg } from 'node:os';
import { performance } from 'node:perf_hooks';
import { pageHashes, restoreChanged } from '../../src/memory/defrost.ts';

const MiB = 1024 * 1024;
const sizes = [64 * MiB, 88 * MiB];
const fractions = [0.005, 0.02, 0.1, 0.25];
const pageSizes = [65536, 4096];
const warmups = 3;
const repeats = 15;

// a seeded generator, so each configuration dirties the same pages with the same masks
function prng(seed: number) {
	let state = seed >>> 0;
	return () => {
		state = (state + 0x6d2b79f5) >>> 0;
		let t = state;
		t = Math.imul(t ^ (t >>> 15), t | 1);
		t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
		return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
	};
}

type Row = {
	memoryMiB: number;
	dirtyFraction: number;
	pageBytes: number;
	pages: number;
	dirtyPages: number;
	arm: 'scan' | 'scan+copy';
	repeat: number;
	ms: number;
	found: number;
	ok: boolean;
};

const [jsonPath, mdPath] = process.argv.slice(2);
if (!jsonPath || !mdPath) throw new Error('usage: defrost-scan.ts <out.jsonl> <out.md>');

const rows: Row[] = [];
const loadStart = loadavg();
let config = 0;

for (const size of sizes) {
	const seed = size / MiB;
	const next = prng(seed);
	const image = new Uint8Array(size);
	for (let i = 0; i < size; i++) image[i] = Math.floor(next() * 256);
	const live = new Uint8Array(size);

	for (const pageBytes of pageSizes) {
		const pages = size / pageBytes;
		const hashes = pageHashes(image, pageBytes);
		const source = (p: number) => image.subarray(p * pageBytes, (p + 1) * pageBytes);

		for (const fraction of fractions) {
			config++;
			const dirtyPages = Math.round(fraction * pages);
			const pick = prng(1000 + config);
			const chosen = new Set<number>();
			while (chosen.size < dirtyPages) chosen.add(Math.floor(pick() * pages));
			const masks = [...chosen].map((p) => ({ p, mask: 1 + Math.floor(pick() * 255) }));

			// restores the image and then writes the dirty pages; not timed
			const prepare = () => {
				live.set(image);
				for (const { p, mask } of masks)
					for (let i = p * pageBytes; i < (p + 1) * pageBytes; i++) live[i]! ^= mask;
			};

			const scan = () => {
				const now = pageHashes(live, pageBytes);
				let found = 0;
				for (let i = 0; i < now.length; i++) if (now[i] !== hashes[i]) found++;
				return found;
			};
			const copy = () => restoreChanged(live, source, hashes, { pageBytes }).copied;

			for (const arm of ['scan', 'scan+copy'] as const) {
				const run = arm === 'scan' ? scan : copy;
				for (let w = 0; w < warmups; w++) {
					prepare();
					run();
				}
				for (let r = 0; r < repeats; r++) {
					prepare();
					const t0 = performance.now();
					const found = run();
					const ms = performance.now() - t0;
					rows.push({
						memoryMiB: size / MiB,
						dirtyFraction: fraction,
						pageBytes,
						pages,
						dirtyPages,
						arm,
						repeat: r,
						ms,
						found,
						ok: found === dirtyPages
					});
				}
			}
		}
	}
}

const loadEnd = loadavg();
const cpu = cpus()[0]?.model ?? 'unknown';
const env = {
	node: process.version,
	platform: `${process.platform} ${process.arch}`,
	cpu,
	loadStart: loadStart.map((x) => Number(x.toFixed(2))),
	loadEnd: loadEnd.map((x) => Number(x.toFixed(2)))
};
writeFileSync(jsonPath, rows.map((r) => JSON.stringify(r)).join('\n') + '\n');

const quantiles = (values: number[]) => {
	const sorted = [...values].sort((a, b) => a - b);
	const mid = sorted.length / 2;
	const median =
		sorted.length % 2 ? sorted[Math.floor(mid)]! : (sorted[mid - 1]! + sorted[mid]!) / 2;
	return { min: sorted[0]!, median, max: sorted[sorted.length - 1]! };
};
const f = (x: number) => x.toFixed(2);

const lines: string[] = [];
lines.push('# Defrost scan microbenchmark');
lines.push('');
lines.push(
	`Node ${env.node} on ${env.platform}, CPU "${env.cpu}". Load average ${env.loadStart.join(' ')} at start, ${env.loadEnd.join(' ')} at end. ` +
		`${repeats} timed repeats after ${warmups} warm-ups per row. Times are milliseconds.`
);
lines.push('');
lines.push(
	'Dirty pages are the image bytes XOR a random nonzero mask, so every byte of a dirty page differs. ' +
		'"scan" hashes every live page and compares it with the image hashes. "scan+copy" is `restoreChanged`, which does the same scan and copies the pages whose hash differs. ' +
		'Times cover the Node 26 run on this Mac only. They are not a claim about any other runtime.'
);
lines.push('');
lines.push(
	'| memory | dirty | page | dirty pages | scan min / median / max | scan+copy min / median / max | runs off |'
);
lines.push('| --- | --- | --- | --- | --- | --- | --- |');
for (const size of sizes)
	for (const pageBytes of pageSizes)
		for (const fraction of fractions) {
			const cell = (arm: Row['arm']) => {
				const group = rows.filter(
					(r) =>
						r.memoryMiB === size / MiB &&
						r.pageBytes === pageBytes &&
						r.dirtyFraction === fraction &&
						r.arm === arm
				);
				const q = quantiles(group.map((r) => r.ms));
				return {
					text: `${f(q.min)} / ${f(q.median)} / ${f(q.max)}`,
					off: group.filter((r) => !r.ok).length
				};
			};
			const scan = cell('scan');
			const copy = cell('scan+copy');
			const dirtyPages = rows.find(
				(r) =>
					r.memoryMiB === size / MiB &&
					r.pageBytes === pageBytes &&
					r.dirtyFraction === fraction
			)!.dirtyPages;
			lines.push(
				`| ${size / MiB} MiB | ${(fraction * 100).toFixed(1)}% | ${pageBytes / 1024} KiB | ${dirtyPages} | ${scan.text} | ${copy.text} | ${scan.off + copy.off} |`
			);
		}
lines.push('');
lines.push(
	`Rows with a found count other than the dirtied count: ${rows.filter((r) => !r.ok).length} of ${rows.length}.`
);
writeFileSync(mdPath, lines.join('\n') + '\n');
console.log(`wrote ${rows.length} rows to ${jsonPath} and ${mdPath}`);
console.log(lines.slice(0, 4).join('\n'));
