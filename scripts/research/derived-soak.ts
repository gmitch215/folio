import { createHash } from 'node:crypto';
import { writeFileSync } from 'node:fs';
import { memoryDerivedCheckpointStore } from '../../src/derived/checkpoint.ts';
import { createPageCodec } from '../../src/derived/codec.ts';
import { loadCheckpoint, saveCheckpoint } from '../../src/memory/continuation.ts';

// node scripts/research/derived-soak.ts out.jsonl [commits] [pages] [edits]
const [out, commitsArg, pagesArg, editsArg] = process.argv.slice(2);
if (!out) throw new Error('usage: derived-soak.ts out.jsonl [commits] [pages] [edits]');
const commits = Number(commitsArg ?? 100_000);
const pages = Number(pagesArg ?? 64);
const edits = Number(editsArg ?? 64);
const every = Math.max(1, Math.floor(commits / 50));

function rng(seed: number): () => number {
	let s = seed >>> 0;
	return () => (s = (Math.imul(s, 1664525) + 1013904223) >>> 0);
}

const next = rng(99);
const memory = new WebAssembly.Memory({ initial: pages, maximum: pages });
const view = new Uint8Array(memory.buffer);
const dv = new DataView(memory.buffer);
for (let p = 0; p < pages; p++)
	if (p % 3)
		for (let i = 0; i < 65536 / 8; i += 2)
			dv.setBigUint64(p * 65536 + i * 8, BigInt(next() % 8000) << 2n, true);

const codec = createPageCodec();
const store = memoryDerivedCheckpointStore({ codec, maxChain: 8 });
const lines: string[] = [];
const started = performance.now();
let worst = 0;
for (let c = 1; c <= commits; c++) {
	for (let e = 0; e < edits; e++) view[next() % view.length] = next() >>> 24;
	const t0 = performance.now();
	saveCheckpoint(store, memory);
	const ms = performance.now() - t0;
	if (ms > worst) worst = ms;
	if (c % every === 0 || c === commits) {
		const s = store.stats();
		const m = process.memoryUsage();
		lines.push(
			JSON.stringify({
				kind: 'sample',
				commit: c,
				elapsedS: Math.round((performance.now() - started) / 1000),
				rss: m.rss,
				heapUsed: m.heapUsed,
				external: m.external,
				arrayBuffers: m.arrayBuffers,
				codecMemory: codec.stats().memory,
				persistUsed: codec.stats().persistUsed,
				rowsWritten: s.rowsWritten,
				rowsDeleted: s.rowsDeleted,
				compactions: s.compactions,
				bytesWritten: s.bytesWritten,
				worstCommitMs: Math.round(worst)
			})
		);
		worst = 0;
	}
}
const fresh = new WebAssembly.Memory({ initial: 1, maximum: pages });
loadCheckpoint(store, fresh);
const sha = (b: Uint8Array) => createHash('sha256').update(b).digest('hex');
lines.push(
	JSON.stringify({
		kind: 'final',
		commits,
		pages,
		edits,
		exact: sha(new Uint8Array(fresh.buffer)) === sha(view),
		liveRows: store.stats().rowsWritten - store.stats().rowsDeleted,
		node: process.version
	})
);
writeFileSync(out, `${lines.join('\n')}\n`);
console.log(lines.at(-1));
