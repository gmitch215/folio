import { closeSync, fstatSync, openSync, readFileSync, readSync, writeFileSync } from 'node:fs';
import {
	createPageCodec,
	createPageDecoder,
	frameMember,
	type PageContext,
	type PageMember
} from '../../src/derived/codec.ts';

const pageBytes = 4096;
const headerBytes = 32;
const naCost = 4100;
const gatePages = 1_000_000;

interface Slot {
	name: PageMember;
	id: number;
}

// native predictor id order, as the record header stores it
const slots: Slot[] = [
	{ name: 'zero', id: 0 },
	{ name: 'const', id: 1 },
	{ name: 'module', id: 2 },
	{ name: 'temporal', id: 3 },
	{ name: 'w32', id: 11 },
	{ name: 'w64', id: 12 },
	{ name: 'zstd', id: 13 },
	{ name: 'raw', id: 14 }
];

type Kind =
	| 'encode_error'
	| 'unknown_member'
	| 'member_not_applicable'
	| 'size'
	| 'not_minimal'
	| 'decode_error'
	| 'roundtrip_codec'
	| 'roundtrip_decoder';

interface Group {
	records: number;
	members: Record<string, number>;
	ties: number;
	libBytes: number;
	nativeMinBytes: number;
}

const [recPath, outPath, limitArg] = process.argv.slice(2);
if (!recPath || !outPath) {
	console.error('usage: derived-replay.ts <records.bin> <out.json> [maxRecords]');
	process.exit(2);
}
const limit = limitArg ? Number(limitArg) : Infinity;

const imageGroup = new Map<number, { group: string; path: string }>();
for (const line of readFileSync(`${recPath}.sources.tsv`, 'utf8').split('\n')) {
	if (line === '') continue;
	const [id, group, path] = line.split('\t') as [string, string, string];
	imageGroup.set(Number(id), { group, path });
}

const groups = new Map<string, Group>();
const groupOf = (name: string): Group => {
	let g = groups.get(name);
	if (!g) {
		g = { records: 0, members: {}, ties: 0, libBytes: 0, nativeMinBytes: 0 };
		groups.set(name, g);
	}
	return g;
};

const counts: Record<Kind, number> = {
	encode_error: 0,
	unknown_member: 0,
	member_not_applicable: 0,
	size: 0,
	not_minimal: 0,
	decode_error: 0,
	roundtrip_codec: 0,
	roundtrip_decoder: 0
};
const examples: Partial<Record<Kind, unknown[]>> = {};
let ties = 0;
let failedRecords = 0;
const histogram: Record<string, number> = {};

const codec = createPageCodec();
const decoder = createPageDecoder();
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

const same = (a: Uint8Array, b: Uint8Array): boolean => Buffer.compare(a, b) === 0;

const hdr = new Uint8Array(headerBytes);
const hdrView = new DataView(hdr.buffer);
const cur = new Uint8Array(pageBytes);
const parent = new Uint8Array(pageBytes);
const module = new Uint8Array(pageBytes);
const into = new Uint8Array(pageBytes);
const into2 = new Uint8Array(pageBytes);
const started = Date.now();
let pos = 0;
let seq = 0;

while (pos < size && seq < limit) {
	readAt(hdr, pos);
	pos += headerBytes;
	const image = hdrView.getUint32(0, true);
	const index = hdrView.getUint32(4, true);
	const flags = hdr[8]!;
	const costs = slots.map((_, k) => hdrView.getUint16(12 + 2 * k, true));
	readAt(cur, pos);
	pos += pageBytes;
	const hasParent = (flags & 1) !== 0;
	const hasModule = (flags & 2) !== 0;
	if (hasParent) {
		readAt(parent, pos);
		pos += pageBytes;
	}
	if (hasModule) {
		readAt(module, pos);
		pos += pageBytes;
	}
	const src = imageGroup.get(image) ?? { group: `image-${image}`, path: '?' };
	const ctx: PageContext = { index };
	if (hasParent) ctx.parent = parent;
	if (hasModule) ctx.module = module;

	// raw always costs naCost; any other member at naCost was refused
	const applicable = slots.map(
		(s, k) =>
			s.name === 'raw' ||
			(costs[k]! < naCost &&
				!(s.name === 'module' && !hasModule) &&
				!(s.name === 'temporal' && !hasParent))
	);
	let minCost = Infinity;
	let minSlot = -1;
	for (let k = 0; k < slots.length; k++) {
		if (applicable[k] && costs[k]! < minCost) {
			minCost = costs[k]!;
			minSlot = k;
		}
	}

	seq++;
	let failed = false;
	const fail = (kind: Kind, member: string | undefined, frameBytes: number | undefined): void => {
		counts[kind]++;
		failed = true;
		const list = (examples[kind] ??= []);
		if (list.length < 25) {
			list.push({
				seq,
				group: src.group,
				image: src.path,
				index,
				member,
				frameBytes,
				costs: Object.fromEntries(slots.map((s, k) => [s.name, costs[k]])),
				flags,
				minMember: minSlot >= 0 ? slots[minSlot]!.name : undefined
			});
		}
	};

	let frame: Uint8Array | undefined;
	try {
		frame = codec.encode(cur, ctx);
	} catch {
		fail('encode_error', undefined, undefined);
	}
	if (frame !== undefined) {
		const member = frameMember(frame);
		const k = slots.findIndex((s) => s.name === member);
		const g = groupOf(src.group);
		g.records++;
		g.libBytes += frame.length;
		g.nativeMinBytes += minCost;
		if (member) histogram[member] = (histogram[member] ?? 0) + 1;
		if (member) g.members[member] = (g.members[member] ?? 0) + 1;

		if (k < 0) {
			fail('unknown_member', member, frame.length);
		} else if (!applicable[k]) {
			fail('member_not_applicable', member, frame.length);
		} else {
			if (frame.length !== costs[k]) fail('size', member, frame.length);
			if (costs[k]! > minCost) fail('not_minimal', member, frame.length);
			else if (k !== minSlot) {
				ties++;
				g.ties++;
			}
		}

		try {
			codec.decode(frame, into, ctx);
			if (!same(into, cur)) fail('roundtrip_codec', member, frame.length);
		} catch {
			fail('decode_error', member, frame.length);
		}
		try {
			decoder.decode(frame, into2, ctx);
			if (!same(into2, cur)) fail('roundtrip_decoder', member, frame.length);
		} catch {
			fail('decode_error', member, frame.length);
		}
	}
	if (failed) failedRecords++;
}
closeSync(fd);

const totals = {
	libBytes: [...groups.values()].reduce((s, g) => s + g.libBytes, 0),
	nativeMinBytes: [...groups.values()].reduce((s, g) => s + g.nativeMinBytes, 0)
};
const gate = seq >= gatePages && Object.values(counts).every((n) => n === 0) ? 'PASS' : 'FAIL';

const report = {
	pages: seq,
	seconds: (Date.now() - started) / 1000,
	gate: { F1: gate, minPages: gatePages },
	failedRecords,
	mismatches: counts,
	ties,
	histogram,
	bytes: totals,
	perGroup: Object.fromEntries([...groups.entries()].sort(([a], [b]) => a.localeCompare(b))),
	examples
};
writeFileSync(outPath, `${JSON.stringify(report, null, 2)}\n`);
console.log(
	JSON.stringify({
		pages: seq,
		gate,
		mismatches: counts,
		ties,
		failedRecords,
		seconds: report.seconds
	})
);
