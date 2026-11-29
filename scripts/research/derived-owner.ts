import { readFileSync, statSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import {
	gunzipSync,
	constants as zlibConstants,
	zstdCompressSync,
	zstdDecompressSync
} from 'node:zlib';
import { createPageCodec } from '../../src/derived/codec.ts';
import { derivedHolder, type HolderMode } from '../../src/derived/holder.ts';
import { moduleImage } from '../../src/derived/module-image.ts';
import { ElasticRegion, type SyncHolder } from '../../src/memory/elastic.ts';

type Arm = 'native' | 'derived' | 'derived-zstd' | 'derived-best' | 'block';

interface Rec {
	seq: number;
	kind: number;
	req: number;
	heap: number;
	touched: Uint32Array;
	written: Uint32Array;
}

interface Bound {
	seq: number;
	mem: string;
}

interface Snap {
	faults: number;
	hits: number;
	zeroFills: number;
	evictions: number;
	writeBacks: number;
	bytesIn: number;
	bytesOut: number;
	staleRefusals: number;
	decodedPages: number;
	encodedPages: number;
	decodeMs: number;
	encodeMs: number;
}

interface Codec {
	decodeMs: number;
	encodeMs: number;
	decodedPages: number;
	encodedPages: number;
}

interface Store {
	holder: SyncHolder;
	codec(): Codec;
	stored(): number;
}

interface WriteLog {
	on: boolean;
	bucket: number;
	counts: Map<number, number>;
}

interface Ctx {
	run: string;
	recs: Rec[];
	bounds: Bound[];
	wins: number[][];
	buckets: number[];
	byteLength: number;
	module: Uint8Array;
	check: boolean;
}

interface Mismatch {
	page: number;
	category: 'written' | 'untouched';
	firstDiff: number;
	region: number;
	image: number;
	lastWriteWindow: number;
	touchedBySeq: number;
	touchedByKind: number;
}

interface Exact {
	window: number;
	touched: number;
	written: number;
	mismatchWritten: number;
	mismatchUntouched: number;
	beyondImage: number;
	examples: Mismatch[];
}

interface PerRequest extends Snap {
	req: number;
	addedMs: number;
}

interface Result {
	arm: Arm;
	chunkBytes: number;
	budget: number;
	frames: number;
	residentBytes: number;
	residentPct: number;
	totals: Snap & { addedMs: number; dirtyEvictionShare: number };
	storedBytes: number;
	addedMsP50: number;
	addedMsP90: number;
	faultsP50: number;
	faultsP90: number;
	absorb: { writes: number; pairs: number; absorbable: number };
	exact: {
		windows: Exact[];
		mismatchWritten: number;
		mismatchUntouched: number;
		beyondImage: number;
	};
	perRequest: PerRequest[];
	replayMs: number;
}

const pageBytes = 4096;
const logicalAlign = 65536;
const noRequest = 0xffffffff;
const boundaryKind = 3;
const gapKind = 0;

function readTrace(run: string): { header: Record<string, unknown>; recs: Rec[] } {
	const raw = gunzipSync(readFileSync(join(run, 'trace.bin.gz')));
	const nl = raw.indexOf(10);
	const header = JSON.parse(raw.subarray(0, nl).toString()) as Record<string, unknown>;
	const head = Number(header.head_bytes);
	const recs: Rec[] = [];
	for (let p = nl + 1; p < raw.length;) {
		const dv = new DataView(raw.buffer, raw.byteOffset + p, head);
		const nt = dv.getUint32(28, true);
		const nw = dv.getUint32(32, true);
		const start = raw.byteOffset + p + head;
		const body = raw.buffer.slice(start, start + 4 * (nt + nw));
		recs.push({
			seq: dv.getUint32(0, true),
			kind: dv.getUint32(4, true),
			req: dv.getUint32(8, true),
			heap: dv.getUint32(24, true),
			touched: new Uint32Array(body, 0, nt),
			written: new Uint32Array(body, 4 * nt, nw)
		});
		p += head + 4 * (nt + nw);
	}
	return { header, recs };
}

function readBounds(run: string): Bound[] {
	const out: Bound[] = [];
	for (const line of readFileSync(join(run, 'marks.jsonl'), 'utf8').trim().split('\n')) {
		const m = JSON.parse(line) as { k: string; seq: number; mem_file?: string };
		if (m.k === 'boundary') out.push({ seq: m.seq, mem: m.mem_file ?? '' });
	}
	return out;
}

// window k is the records after boundary k-1 up to and including boundary k
function splitWindows(recs: Rec[], bounds: Bound[]): number[][] {
	const wins: number[][] = [];
	let cur: number[] = [];
	recs.forEach((r, i) => {
		cur.push(i);
		if (r.kind === boundaryKind) {
			wins.push(cur);
			cur = [];
		}
	});
	if (cur.length > 0) throw new Error('trace ends inside a window');
	if (wins.length !== bounds.length)
		throw new Error(`${wins.length} windows, ${bounds.length} boundary marks`);
	wins.forEach((w, k) => {
		if (recs[w[w.length - 1]!]!.seq !== bounds[k]!.seq)
			throw new Error(`window ${k} does not end at boundary seq ${bounds[k]!.seq}`);
	});
	return wins;
}

// gaps belong to the request that follows them, boundaries to the one before
function bucketsOf(recs: Rec[]): number[] {
	const prev: number[] = [];
	let last = -1;
	for (const r of recs) {
		if (r.req !== noRequest) last = r.req;
		prev.push(last);
	}
	const next = new Array<number>(recs.length);
	let upcoming = -1;
	for (let i = recs.length - 1; i >= 0; i--) {
		if (recs[i]!.req !== noRequest) upcoming = recs[i]!.req;
		next[i] = upcoming;
	}
	return recs.map((r, i) => {
		if (r.req !== noRequest) return r.req;
		const first = r.kind === gapKind ? next[i]! : prev[i]!;
		if (first >= 0) return first;
		return r.kind === gapKind ? prev[i]! : next[i]!;
	});
}

function logicalBytes(recs: Rec[], bounds: Bound[], run: string): number {
	let pages = 0;
	for (const r of recs) pages = Math.max(pages, r.heap);
	for (const b of bounds) pages = Math.max(pages, statSync(join(run, b.mem)).size / pageBytes);
	return Math.ceil((pages * pageBytes) / logicalAlign) * logicalAlign;
}

function zeroCodec(): Codec {
	return { decodeMs: 0, encodeMs: 0, decodedPages: 0, encodedPages: 0 };
}

function nativeStore(): Store {
	const chunks = new Map<number, { version: number; bytes: Uint8Array }>();
	let stored = 0;
	const holder: SyncHolder = {
		read(index, into) {
			const e = chunks.get(index);
			if (!e) return undefined;
			into.set(e.bytes);
			return e.version;
		},
		write(index, version, bytes) {
			stored -= chunks.get(index)?.bytes.length ?? 0;
			const copy = bytes.slice();
			stored += copy.length;
			chunks.set(index, { version, bytes: copy });
		}
	};
	return { holder, codec: zeroCodec, stored: () => stored };
}

function blockStore(): Store {
	const chunks = new Map<number, { version: number; data: Uint8Array }>();
	const codec = zeroCodec();
	const level = { params: { [zlibConstants.ZSTD_c_compressionLevel]: 1 } };
	let stored = 0;
	const holder: SyncHolder = {
		read(index, into) {
			const e = chunks.get(index);
			if (!e) return undefined;
			const t0 = performance.now();
			const plain = zstdDecompressSync(e.data);
			codec.decodeMs += performance.now() - t0;
			into.set(plain);
			return e.version;
		},
		write(index, version, bytes) {
			const t0 = performance.now();
			const data = zstdCompressSync(bytes, level);
			codec.encodeMs += performance.now() - t0;
			stored -= chunks.get(index)?.data.length ?? 0;
			stored += data.length;
			chunks.set(index, { version, data });
		}
	};
	return { holder, codec: () => ({ ...codec }), stored: () => stored };
}

function derivedStore(module: Uint8Array, mode: HolderMode): Store {
	const holder = derivedHolder(createPageCodec(), { module, mode, zstdLevel: 1 });
	return {
		holder,
		codec: () => {
			const s = holder.stats();
			return {
				decodeMs: s.decodeMs,
				encodeMs: s.encodeMs,
				decodedPages: s.decodedPages,
				encodedPages: s.encodedPages
			};
		},
		stored: () => holder.stats().storedBytes
	};
}

function makeStore(arm: Arm, module: Uint8Array): Store {
	if (arm === 'native') return nativeStore();
	if (arm === 'block') return blockStore();
	if (arm === 'derived-zstd') return derivedStore(module, 'zstd');
	if (arm === 'derived-best') return derivedStore(module, 'derived');
	return derivedStore(module, 'pages');
}

// counts the write-backs a replay makes, keyed by request and chunk
function counting(inner: SyncHolder, log: WriteLog): SyncHolder {
	return {
		read: (index, into) => inner.read(index, into),
		write(index, version, bytes) {
			if (log.on) {
				const key = log.bucket * 4294967296 + index;
				log.counts.set(key, (log.counts.get(key) ?? 0) + 1);
			}
			inner.write(index, version, bytes);
		}
	};
}

function zeroSnap(): Snap {
	return {
		faults: 0,
		hits: 0,
		zeroFills: 0,
		evictions: 0,
		writeBacks: 0,
		bytesIn: 0,
		bytesOut: 0,
		staleRefusals: 0,
		decodedPages: 0,
		encodedPages: 0,
		decodeMs: 0,
		encodeMs: 0
	};
}

function snap(region: ElasticRegion, store: Store): Snap {
	const s = region.stats();
	const c = store.codec();
	return {
		faults: s.faults,
		hits: s.hits,
		zeroFills: s.zeroFills,
		evictions: s.evictions,
		writeBacks: s.writeBacks,
		bytesIn: s.bytesIn,
		bytesOut: s.bytesOut,
		staleRefusals: s.staleRefusals,
		decodedPages: c.decodedPages,
		encodedPages: c.encodedPages,
		decodeMs: c.decodeMs,
		encodeMs: c.encodeMs
	};
}

function delta(a: Snap, b: Snap): Snap {
	const out = zeroSnap();
	for (const k of Object.keys(out) as (keyof Snap)[]) out[k] = a[k] - b[k];
	return out;
}

function accumulate(acc: Snap, d: Snap): void {
	for (const k of Object.keys(acc) as (keyof Snap)[]) acc[k] += d[k];
}

// reads every touched page of the window through the region and compares it with image k
function checkWindow(
	region: ElasticRegion,
	recs: Rec[],
	win: number[],
	img: Uint8Array,
	k: number,
	lastWrite: Map<number, number>
): Exact {
	const touched = new Set<number>();
	const written = new Set<number>();
	for (const i of win) {
		for (const p of recs[i]!.touched) touched.add(p);
		for (const w of recs[i]!.written) written.add(w);
	}
	const out: Exact = {
		window: k,
		touched: touched.size,
		written: written.size,
		mismatchWritten: 0,
		mismatchUntouched: 0,
		beyondImage: 0,
		examples: []
	};
	const buf = new Uint8Array(pageBytes);
	for (const p of touched) {
		const at = p * pageBytes;
		if (at + pageBytes > img.length) {
			out.beyondImage++;
			continue;
		}
		region.read(at, buf);
		const want = img.subarray(at, at + pageBytes);
		if (Buffer.compare(buf, want) === 0) continue;
		const category = written.has(p) ? 'written' : 'untouched';
		if (category === 'written') out.mismatchWritten++;
		else out.mismatchUntouched++;
		if (out.examples.length < 8) {
			let d = 0;
			while (buf[d] === want[d]) d++;
			const first = recs[win.find((i) => recs[i]!.touched.includes(p))!]!;
			out.examples.push({
				page: p,
				category,
				firstDiff: d,
				region: buf[d]!,
				image: want[d]!,
				lastWriteWindow: lastWrite.get(p) ?? -1,
				touchedBySeq: first.seq,
				touchedByKind: first.kind
			});
		}
	}
	return out;
}

function pct(xs: number[], q: number): number {
	const s = [...xs].sort((a, b) => a - b);
	if (s.length === 0) return 0;
	return s[Math.min(s.length - 1, Math.ceil(q * s.length) - 1)]!;
}

function runConfig(c: Ctx, arm: Arm, chunkBytes: number, budget: number): Result {
	const frames = Math.max(1, Math.round(budget * (c.byteLength / chunkBytes)));
	const store = makeStore(arm, c.module);
	const log: WriteLog = { on: false, bucket: -1, counts: new Map() };
	const geometry = {
		byteLength: c.byteLength,
		chunkBytes,
		frames,
		holder: counting(store.holder, log)
	};

	// the first boundary image is loaded and flushed, then a fresh window starts cold on it
	const loader = new ElasticRegion(geometry);
	loader.write(0, readFileSync(join(c.run, c.bounds[0]!.mem)));
	loader.flush();
	const region = new ElasticRegion(geometry);
	region.restoreTable(loader.snapshotTable());

	const total = zeroSnap();
	const perReq = new Map<number, Snap>();
	const exact: Exact[] = [];
	const lastWrite = new Map<number, number>();
	const page = new Uint8Array(pageBytes);
	const t0 = performance.now();
	for (let k = 1; k < c.wins.length; k++) {
		const img = readFileSync(join(c.run, c.bounds[k]!.mem));
		log.on = true;
		for (const i of c.wins[k]!) {
			const rec = c.recs[i]!;
			const bucket = c.buckets[i]!;
			if (bucket < 0) throw new Error(`record ${i} belongs to no request`);
			log.bucket = bucket;
			const before = snap(region, store);
			for (const p of rec.touched) region.read(p * pageBytes, page);
			for (const w of rec.written) {
				const at = w * pageBytes;
				if (at + pageBytes > img.length)
					throw new Error(`written page ${w} is past image ${k}`);
				region.write(at, img.subarray(at, at + pageBytes));
			}
			const d = delta(snap(region, store), before);
			accumulate(total, d);
			let acc = perReq.get(bucket);
			if (!acc) {
				acc = zeroSnap();
				perReq.set(bucket, acc);
			}
			accumulate(acc, d);
		}
		log.on = false;
		if (c.check) exact.push(checkWindow(region, c.recs, c.wins[k]!, img, k, lastWrite));
		for (const i of c.wins[k]!) for (const w of c.recs[i]!.written) lastWrite.set(w, k);
	}
	const replayMs = performance.now() - t0;

	const perRequest: PerRequest[] = [...perReq.entries()]
		.sort(([a], [b]) => a - b)
		.map(([req, s]) => ({ req, ...s, addedMs: s.decodeMs + s.encodeMs }));
	let writes = 0;
	for (const v of log.counts.values()) writes += v;
	const sum = (f: (e: Exact) => number): number => exact.reduce((a, e) => a + f(e), 0);

	return {
		arm,
		chunkBytes,
		budget,
		frames,
		residentBytes: frames * chunkBytes,
		residentPct: (100 * frames * chunkBytes) / c.byteLength,
		totals: {
			...total,
			addedMs: total.decodeMs + total.encodeMs,
			dirtyEvictionShare: total.evictions ? total.writeBacks / total.evictions : 0
		},
		storedBytes: store.stored(),
		addedMsP50: pct(
			perRequest.map((r) => r.addedMs),
			0.5
		),
		addedMsP90: pct(
			perRequest.map((r) => r.addedMs),
			0.9
		),
		faultsP50: pct(
			perRequest.map((r) => r.faults),
			0.5
		),
		faultsP90: pct(
			perRequest.map((r) => r.faults),
			0.9
		),
		absorb: { writes, pairs: log.counts.size, absorbable: writes - log.counts.size },
		exact: {
			windows: exact,
			mismatchWritten: sum((e) => e.mismatchWritten),
			mismatchUntouched: sum((e) => e.mismatchUntouched),
			beyondImage: sum((e) => e.beyondImage)
		},
		perRequest,
		replayMs
	};
}

function main(): void {
	const argv = process.argv.slice(2);
	const [run, out] = argv;
	if (!run || !out)
		throw new Error(
			'usage: derived-owner.ts <run dir> <out json> [--arms=] [--chunks=] [--budgets=] [--no-check]'
		);
	const opt = (name: string): string | undefined =>
		argv.find((a) => a.startsWith(`--${name}=`))?.slice(name.length + 3);
	const arms = (opt('arms') ?? 'native,derived,block').split(',') as Arm[];
	const chunks = (opt('chunks') ?? '4096,65536').split(',').map(Number);
	const budgets = (opt('budgets') ?? '0.0625,0.125,0.25,0.5,1').split(',').map(Number);
	const check = !argv.includes('--no-check');

	const { header, recs } = readTrace(run);
	const bounds = readBounds(run);
	const ctx: Ctx = {
		run,
		recs,
		bounds,
		wins: splitWindows(recs, bounds),
		buckets: bucketsOf(recs),
		byteLength: logicalBytes(recs, bounds, run),
		module: moduleImage(readFileSync(join(run, 'module.wasm'))).image,
		check
	};

	const results: Result[] = [];
	const meta = {
		run,
		header,
		records: recs.length,
		boundaries: bounds.map((b) => b.mem),
		byteLength: ctx.byteLength,
		check,
		node: process.version,
		arms,
		chunks,
		budgets,
		plainTimes: null
	};
	for (const arm of arms)
		for (const chunkBytes of chunks)
			for (const budget of budgets) {
				const r = runConfig(ctx, arm, chunkBytes, budget);
				results.push(r);
				const t = r.totals;
				console.error(
					[
						arm,
						chunkBytes,
						budget,
						r.frames,
						t.faults,
						t.evictions,
						t.writeBacks,
						t.decodeMs.toFixed(0),
						t.encodeMs.toFixed(0),
						r.exact.mismatchWritten,
						r.exact.mismatchUntouched,
						(r.replayMs / 1000).toFixed(1) + 's'
					].join(' ')
				);
				writeFileSync(out, JSON.stringify({ meta, results }, null, '\t') + '\n');
			}
}

main();
