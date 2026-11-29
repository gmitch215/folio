import { closeSync, fstatSync, openSync, readSync, writeFileSync } from 'node:fs';
import { loadavg } from 'node:os';
import { performance } from 'node:perf_hooks';
import {
	createPageCodec,
	createPageDecoder,
	type PageContext,
	type PageMember
} from '../../src/derived/codec.ts';

const pageBytes = 4096;
const headerBytes = 32;
const perWinner = 250;
const extra = 250;
const warmPasses = 3;
const calls = 7;

const winners: PageMember[] = ['zero', 'const', 'module', 'temporal', 'w32', 'w64', 'zstd', 'raw'];
const idToName: Record<number, PageMember> = {
	0: 'zero',
	1: 'const',
	2: 'module',
	3: 'temporal',
	11: 'w32',
	12: 'w64',
	13: 'zstd',
	14: 'raw'
};

const [recPath, outPath, label = 'run'] = process.argv.slice(2);
if (!recPath || !outPath) {
	console.error('usage: derived-bench.ts <records.bin> <out.json> [label]');
	process.exit(2);
}

const fd = openSync(recPath, 'r');
const size = fstatSync(fd).size;

function readAt(buf: Uint8Array, at: number): void {
	let got = 0;
	while (got < buf.length) {
		const n = readSync(fd, buf, got, buf.length - got, at + got);
		if (n === 0) throw new Error(`short read at ${at + got}`);
		got += n;
	}
}

interface Entry {
	at: number;
	flags: number;
	index: number;
	winner: PageMember;
}

const hdr = new Uint8Array(headerBytes);
const hdrView = new DataView(hdr.buffer);
const entries: Entry[] = [];
let pos = 0;
while (pos < size) {
	readAt(hdr, pos);
	const flags = hdr[8]!;
	const winner = idToName[hdr[9]!];
	if (winner === undefined) throw new Error(`unknown winner id ${hdr[9]} at ${pos}`);
	entries.push({ at: pos, flags, index: hdrView.getUint32(4, true), winner });
	pos += headerBytes + pageBytes * (1 + (flags & 1) + ((flags >> 1) & 1));
}

let rngState = 0x5eed1234;
function rand(): number {
	rngState = (rngState + 0x6d2b79f5) | 0;
	let t = Math.imul(rngState ^ (rngState >>> 15), 1 | rngState);
	t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
	return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
}

function take(list: number[], n: number): number[] {
	const a = list.slice();
	for (let i = 0; i < Math.min(n, a.length); i++) {
		const j = i + Math.floor(rand() * (a.length - i));
		[a[i], a[j]] = [a[j]!, a[i]!];
	}
	return a.slice(0, Math.min(n, a.length));
}

const byWinner = new Map<PageMember, number[]>();
entries.forEach((e, i) => {
	const list = byWinner.get(e.winner) ?? [];
	list.push(i);
	byWinner.set(e.winner, list);
});

const picked = new Set<number>();
const sample: { i: number; stratum: PageMember }[] = [];
for (const w of winners) {
	for (const i of take(byWinner.get(w) ?? [], perWinner)) {
		picked.add(i);
		sample.push({ i, stratum: w });
	}
}
for (const w of ['zero', 'const'] as PageMember[]) {
	const free = (byWinner.get(w) ?? []).filter((i) => !picked.has(i));
	for (const i of take(free, extra)) {
		picked.add(i);
		sample.push({ i, stratum: w });
	}
}

interface Item {
	stratum: PageMember;
	cur: Uint8Array;
	ctx: PageContext;
}
const codec = createPageCodec();
const decoder = createPageDecoder();
function readPage(at: number): Uint8Array {
	const b = new Uint8Array(pageBytes);
	readAt(b, at);
	return b;
}

const items: Item[] = [];
for (const { i, stratum } of sample) {
	const e = entries[i]!;
	let p = e.at + headerBytes;
	const cur = readPage(p);
	p += pageBytes;
	const ctx: PageContext = { index: e.index };
	if (e.flags & 1) {
		ctx.parent = readPage(p);
		p += pageBytes;
	}
	if (e.flags & 2) ctx.module = readPage(p);
	items.push({ stratum, cur, ctx });
}
closeSync(fd);

const frames = items.map((it) => codec.encode(it.cur, it.ctx));
const into = new Uint8Array(pageBytes);

function median(xs: number[]): number {
	const s = xs.slice().sort((a, b) => a - b);
	return s[Math.floor(s.length / 2)]!;
}
function p99(xs: number[]): number {
	const s = xs.slice().sort((a, b) => a - b);
	return s[Math.min(s.length - 1, Math.ceil(0.99 * s.length) - 1)]!;
}

function timePerPage(run: (idx: number) => void): number[] {
	const per: number[] = [];
	for (let idx = 0; idx < items.length; idx++) {
		const times: number[] = [];
		for (let c = 0; c < calls; c++) {
			const t0 = performance.now();
			run(idx);
			times.push((performance.now() - t0) * 1000);
		}
		per.push(median(times));
	}
	return per;
}

const encodeRun = (idx: number) => codec.encode(items[idx]!.cur, items[idx]!.ctx);
const decodeRun = (idx: number) => codec.decode(frames[idx]!, into, items[idx]!.ctx);
const decoderRun = (idx: number) => decoder.decode(frames[idx]!, into, items[idx]!.ctx);

const load0 = loadavg()[0];
for (let w = 0; w < warmPasses; w++) {
	for (let idx = 0; idx < items.length; idx++) {
		encodeRun(idx);
		decodeRun(idx);
		decoderRun(idx);
	}
}
const encodePer = timePerPage(encodeRun);
const decodePer = timePerPage(decodeRun);
const decoderPer = timePerPage(decoderRun);
const load1 = loadavg()[0];

function summarize(per: number[]) {
	const byStratum: Record<string, number[]> = {};
	items.forEach((it, idx) => {
		(byStratum[it.stratum] ??= []).push(per[idx]!);
	});
	const members = Object.fromEntries(
		Object.entries(byStratum).map(([m, xs]) => [
			m,
			{ n: xs.length, medianUs: median(xs), p99Us: p99(xs) }
		])
	);
	return { n: per.length, medianUs: median(per), p99Us: p99(per), members };
}

const report = {
	label,
	pages: items.length,
	strata: Object.fromEntries(
		winners.map((w) => [w, items.filter((it) => it.stratum === w).length])
	),
	loadavg1: { before: load0, after: load1 },
	encode: summarize(encodePer),
	decode: summarize(decodePer),
	decoderOnly: summarize(decoderPer),
	wasm: { codec: codec.stats(), decoder: decoder.stats() },
	limits: { decodeMedianUs: 6, decodeP99Us: 20, encodeMedianUs: 30 }
};
writeFileSync(outPath, `${JSON.stringify(report, null, 2)}\n`);
console.log(
	JSON.stringify({
		label,
		pages: report.pages,
		encodeMedian: report.encode.medianUs,
		decodeMedian: report.decode.medianUs,
		decodeP99: report.decode.p99Us,
		decoderOnlyMedian: report.decoderOnly.medianUs
	})
);
