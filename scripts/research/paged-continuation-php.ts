import { createHash } from 'node:crypto';
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { DatabaseSync, type SQLOutputValue } from 'node:sqlite';
import { sqlDerivedCheckpointStore } from '../../src/derived/checkpoint.ts';
import { CheckpointError, hashPages, type CheckpointStore } from '../../src/memory/continuation.ts';
import {
	loadPagedCheckpoint,
	savePagedCheckpoint,
	type PagedGuest
} from '../../src/memory/paged-continuation.ts';
import { arms, program, runArm } from './derived-pager-php.ts';
import {
	LogicalHeap,
	Pager,
	RawPoolStore,
	physicalPagesFor,
	type Layout
} from './elastic-pager.ts';

// the call-shape translation of the tuned interpreter, read in place from the consumer tree
// (never copied into the repo, never written); its glue and layout are pinned by hash
const WORKER = process.env.DRUPFLARE_WORKER ?? '/Users/gamer/gmitch215/drupflare/worker';
const INTERP = join(WORKER, '.interp');
const WASM_SHA = 'da07540d3ea5e51ff00aa9656b84b9286a0473d9dd68fb03eff3e884d8d71de4';
const GLUE_SHA = 'abbde49e6fb1d454aa696de182650da30e99e16ffa0aace2351013b4f775ef54';
const PAGE = 65536;
const MIB = 1048576;
const FRAMES = 512;
const CAP_MIB = 1024;
const GROUP_PAGES = 16;
const N = Number(process.env.P2_STRINGS ?? 1500);
const VIEW_NAMES: Record<string, string> = {
	Int8Array: 'HEAP8',
	Uint8Array: 'HEAPU8',
	Int16Array: 'HEAP16',
	Uint16Array: 'HEAPU16',
	Int32Array: 'HEAP32',
	Uint32Array: 'HEAPU32',
	Float32Array: 'HEAPF32',
	Float64Array: 'HEAPF64'
};
const PREFIX = 'cfw_contd_';
const ZERO = hashPages(new Uint8Array(PAGE));

const sha = (bytes: Uint8Array | string) => createHash('sha256').update(bytes).digest('hex');

const isZeroHash = (hashes: Uint32Array, page: number) =>
	hashes[page * 2] === ZERO[0] && hashes[page * 2 + 1] === ZERO[1];

function pinned() {
	const wasm = readFileSync(join(INTERP, 'php8.5.elastic-call.wasm'));
	const glue = readFileSync(join(INTERP, 'php8.5-worker.elastic.mjs'));
	if (sha(wasm) !== WASM_SHA) throw new Error(`call wasm sha256 ${sha(wasm)} is not ${WASM_SHA}`);
	if (sha(glue) !== GLUE_SHA) throw new Error(`glue sha256 ${sha(glue)} is not ${GLUE_SHA}`);
	const layout = JSON.parse(readFileSync(join(INTERP, 'php8.5.elastic-call.json'), 'utf8'));
	layout.frameRuns = layout.frameRuns.map(([lo, hi]: [number, number | null]) => [
		lo,
		hi ?? Infinity
	]);
	return { wasm, layout: layout as Layout, wasmSha: sha(wasm), glueSha: sha(glue) };
}

// sqlite binding of the store's blob arguments, as the tests map them
function sqlOf(db: DatabaseSync) {
	return {
		exec(query: string, ...bindings: (string | number | null | ArrayBuffer)[]) {
			const args = bindings.map((v) => (v instanceof ArrayBuffer ? new Uint8Array(v) : v));
			const statement = db.prepare(query);
			const rows = /^\s*select/i.test(query)
				? (statement.all(...(args as SQLOutputValue[])) as Record<string, unknown>[])
				: (statement.run(...(args as SQLOutputValue[])), []);
			return { toArray: () => rows };
		}
	};
}

type Host = {
	raw: any;
	php: any;
	pager: Pager;
	memory: WebAssembly.Memory;
	out: string[];
};

const env = pinned();
const glueUrl = join(INTERP, 'php8.5-worker.elastic.mjs');
const { default: factory } = await import(glueUrl);
const { PhpBase } = await import(join(WORKER, 'node_modules/php-wasm/PhpBase.mjs'));
const module = new WebAssembly.Module(env.wasm);

// a new isolate: new memory, new pager over a scratch store, new instance of the same module
async function boot(frames = FRAMES): Promise<Host> {
	const physical = physicalPagesFor(env.layout, frames);
	const memory = new WebAssembly.Memory({ initial: physical, maximum: physical });
	const pager = new Pager({
		memory,
		layout: env.layout,
		frames,
		store: new RawPoolStore(),
		logicalBytes: env.layout.heapStart * PAGE
	});
	const heap = new LogicalHeap(pager);
	const out: string[] = [];
	const php = new PhpBase(Promise.resolve({ default: factory }), {
		ini: 'memory_limit=2G\ndisplay_errors=1',
		printErr: (t: string) => out.push(`err: ${t}`),
		__folioHeap: heap,
		__folioHeapHook: (view: { constructor: { name: string } }) =>
			heap.views[VIEW_NAMES[view.constructor.name]! as keyof LogicalHeap['views']],
		instantiateWasm(
			imports: WebAssembly.Imports,
			receive: (i: WebAssembly.Instance, m: WebAssembly.Module) => void
		) {
			const e = imports.env as Record<string, unknown>;
			e.memory = memory;
			e.emscripten_resize_heap = (requested: number) => {
				if (requested > CAP_MIB * MIB) return 0;
				pager.logicalBytes = Math.max(
					pager.logicalBytes,
					Math.ceil(requested / PAGE) * PAGE
				);
				return 1;
			};
			Object.assign((imports.folio ??= {}), pager.imports.folio);
			WebAssembly.instantiate(module, imports).then((i) => receive(i, module));
			return {};
		}
	});
	php.addEventListener('output', (e: { detail?: unknown }) => {
		out.push(...([] as string[]).concat((e.detail as string[]) ?? []));
	});
	const raw = await php.binary;
	return { raw, php, pager, memory, out };
}

const arm = (h: Host, polls: number) =>
	h.raw.ccall('zend_wasm_slice_arm', 'number', ['number', 'number'], [polls, 0]);
const stat = (h: Host, which: number) =>
	h.raw.ccall('zend_wasm_slice_stat', 'number', ['number'], [which]);

// the outer call of the consumer's shape: output bracketed by \x01, the park state last
type Step = { state: string; body: string; text: string };

async function step(h: Host, code: string): Promise<Step> {
	h.out.length = 0;
	await h.php.run(code);
	const text = h.out.join('');
	const m = /^\x01([\s\S]*)(PARKED_INTERRUPT|PARKED|DONE)\x01$/.exec(text);
	if (!m) throw new Error(`no state marker: ${JSON.stringify(text.slice(0, 200))}`);
	return { state: m[2]!, body: m[1]!, text };
}

const parkRun = (fragment: string) => {
	const encoded = Buffer.from(fragment).toString('base64');
	return `<?php echo "\\x01", cfw_park_run(base64_decode("${encoded}")), "\\x01";`;
};
const parkResume = `<?php echo "\\x01", cfw_park_resume_interrupt(), "\\x01";`;
const fragmentOf = (code: string) => code.replace(/^<\?php\n/, '');

// the program with a 2 MiB zero string kept alive before the strings, so the heap holds zero pages
// between written pages; its output is the same sum line as the plain program
function zeroProgram(n: number): string {
	const source = program(n);
	const marked = source.replace('$a = [];', '$zero = str_repeat("\\0", 2097152);\n$a = [];');
	if (marked === source) throw new Error('zero program marker not found');
	return marked;
}

// reports the park probe and the polls one unsliced run of the program consumes
async function calibrate() {
	const h = await boot();
	await h.php.run(`<?php echo json_encode(['park' => function_exists('cfw_park_run')]);`);
	const probeOut = h.out.join('');
	console.log(JSON.stringify({ wasmSha: env.wasmSha, glueSha: env.glueSha, probe: probeOut }));
	const BIG = 1_000_000_000;
	arm(h, BIG);
	const before = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10].map((w) => stat(h, w));
	const s = await step(h, parkRun(fragmentOf(program(N))));
	const after = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10].map((w) => stat(h, w));
	arm(h, 0);
	console.log(JSON.stringify({ state: s.state, bodyTail: s.body.slice(-60), before, after }));
}

const counted = (store: CheckpointStore, rec: { rows: number[]; stored: number[] }) =>
	({
		...store,
		commit(manifest: Parameters<CheckpointStore['commit']>[0], pages: Map<number, Uint8Array>) {
			const r = store.commit(manifest, pages);
			if (r) {
				rec.rows.push(r.rowsWritten);
				rec.stored.push(r.storedBytes);
			}
			return r;
		}
	}) as CheckpointStore;

// stands in for the store before the zero-page fix: a commit that leaves a zero page out of a group
// it touches has no block for that page, which the old rewrite refused. Approximation: refuses on
// any touched group, not only on a keyframe rewrite, so it is a stricter check than the old store.
function refusingZeroGaps(store: CheckpointStore): CheckpointStore {
	return {
		...store,
		commit(manifest, pages) {
			const pageCount = manifest.byteLength / PAGE;
			const groups = new Set([...pages.keys()].map((p) => Math.floor(p / GROUP_PAGES)));
			for (const g of groups)
				for (let p = g * GROUP_PAGES; p < Math.min((g + 1) * GROUP_PAGES, pageCount); p++)
					if (!pages.has(p) && isZeroHash(manifest.hashes, p))
						throw new CheckpointError(
							'manifest',
							`page ${p} has no block in its group`
						);
			return store.commit(manifest, pages);
		}
	} as CheckpointStore;
}

type CutRecord = {
	epoch: number;
	pagesWritten: number;
	pagesReceived: number;
	omittedZero: number;
	zeroInCheckpoint: number;
	rows: number;
	stored: number;
	ckMs: number;
	restoreMs: number;
};

// one isolate per segment; a cut commits the paged checkpoint and the next isolate restores it
async function sliced(
	source: string,
	cuts: number,
	seg: number,
	opts: { refuseZeroGaps?: boolean } = {}
) {
	const db = new DatabaseSync(':memory:');
	const mk = () => sqlDerivedCheckpointStore(sqlOf(db) as never, { prefix: PREFIX });
	const perCut: CutRecord[] = [];
	const started = performance.now();
	let h = await boot();
	arm(h, seg);
	let s = await step(h, parkRun(fragmentOf(source)));
	const states = [s.state];
	for (let c = 0; c < cuts; c++) {
		if (s.state !== 'PARKED_INTERRUPT') throw new Error(`cut ${c + 1}: state ${s.state}`);
		arm(h, 0);
		const save = mk();
		const pre = save.latest();
		const receivedBefore = save.stats().pagesReceived;
		const sink = { rows: [] as number[], stored: [] as number[] };
		const target = counted(opts.refuseZeroGaps ? refusingZeroGaps(save) : save, sink);
		const t0 = performance.now();
		const saved = savePagedCheckpoint(target, h.pager as unknown as PagedGuest);
		const ckMs = performance.now() - t0;
		const post = save.latest()!;
		const pageCount = post.byteLength / PAGE;
		let omittedZero = 0;
		let zeroInCheckpoint = 0;
		for (let p = 0; p < pageCount; p++) {
			if (!isZeroHash(post.hashes, p)) continue;
			zeroInCheckpoint++;
			const unchanged =
				pre !== undefined && p < pre.byteLength / PAGE && isZeroHash(pre.hashes, p);
			if (!unchanged) omittedZero++;
		}
		h = await boot();
		const t1 = performance.now();
		const loaded = loadPagedCheckpoint(mk(), h.pager as unknown as PagedGuest);
		const restoreMs = performance.now() - t1;
		if (!loaded || loaded.epoch !== saved.epoch)
			throw new Error(`restore found epoch ${loaded?.epoch}, saved ${saved.epoch}`);
		perCut.push({
			epoch: saved.epoch,
			pagesWritten: saved.pagesWritten,
			pagesReceived: save.stats().pagesReceived - receivedBefore,
			omittedZero,
			zeroInCheckpoint,
			rows: sink.rows.reduce((a, b) => a + b, 0),
			stored: sink.stored.reduce((a, b) => a + b, 0),
			ckMs: Math.round(ckMs * 10) / 10,
			restoreMs: Math.round(restoreMs * 10) / 10
		});
		arm(h, c + 1 < cuts ? seg : 0);
		s = await step(h, parkResume);
		states.push(s.state);
	}
	if (s.state !== 'DONE') throw new Error(`final state ${s.state}`);
	return { body: s.body, states, ms: Math.round(performance.now() - started), perCut };
}

async function unsliced(source: string, total: { polls: number }) {
	const h = await boot();
	const BIG = 1_000_000_000;
	arm(h, BIG);
	const before = stat(h, 6);
	const s = await step(h, parkRun(fragmentOf(source)));
	total.polls = before - stat(h, 6);
	arm(h, 0);
	return s;
}

// derived SQL store only: the program, then the program with a zero string; one and two cuts,
// n repetitions; plus one refusing-store run per source as the falsifier
async function zeros(reps: number) {
	const native = arms(8).native!();
	const sources = { program: program(N), zero: zeroProgram(N) } as const;
	for (let rep = 0; rep < reps; rep++) {
		const nat = await runArm(native, program(N));
		console.log(
			JSON.stringify({ arm: 'native', rep, body: nat.output, sha256: sha(nat.output) })
		);
		for (const [label, source] of Object.entries(sources)) {
			const total = { polls: 0 };
			const u = await unsliced(source, total);
			const uBody = u.body.trim();
			console.log(
				JSON.stringify({
					arm: `${label}-unsliced`,
					rep,
					state: u.state,
					polls: total.polls,
					equalNative: uBody === nat.output,
					sha256: sha(uBody)
				})
			);
			for (const cuts of [1, 2] as const) {
				const seg = Math.floor(total.polls / (cuts + 1));
				const r = await sliced(source, cuts, seg);
				const body = r.body.trim();
				console.log(
					JSON.stringify({
						arm: `${label}-derived-${cuts}cut`,
						rep,
						seg,
						equalUnsliced: body === uBody,
						equalNative: body === nat.output,
						sha256: sha(body),
						...r,
						body: undefined
					})
				);
			}
			if (rep === 0) {
				const seg = Math.floor(total.polls / 2);
				try {
					const r = await sliced(source, 1, seg, { refuseZeroGaps: true });
					console.log(
						JSON.stringify({
							arm: `${label}-falsifier-refuse-zero-gaps`,
							rep,
							outcome: 'completed',
							equalNative: r.body.trim() === nat.output,
							...r,
							body: undefined
						})
					);
				} catch (error) {
					console.log(
						JSON.stringify({
							arm: `${label}-falsifier-refuse-zero-gaps`,
							rep,
							outcome: 'refused',
							error: (error as Error).message
						})
					);
				}
			}
		}
	}
}

if (process.argv[2] === 'calibrate') await calibrate();
if (process.argv[2] === 'zeros') await zeros(Number(process.argv[3] ?? 3));
