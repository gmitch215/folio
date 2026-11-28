// checks an adapter output directory against the adapter contract; the
// engine's ingester enforces the same rules, so a pass here means the engine will accept the manifest.
// with --adapters it also recomputes the correctness check the way the engine does
// usage: node check_manifest.ts [--adapters <ROOT/adapters>] <out-dir>
import { createHash } from 'node:crypto';
import { lstatSync, readFileSync, realpathSync, statSync } from 'node:fs';
import { join } from 'node:path';

type J = any;

const PROVENANCE = new Set(['corpus', 'npm', 'pyodide', 'source-built', 'benchmark', 'production']);
const NAME = /^[A-Za-z0-9._-]{1,48}$/;
const HEX = /^[0-9a-f]{64}$/;
const GIB = 2 ** 30;
const MAGIC = Buffer.from([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);

const isDict = (x: unknown): x is J => typeof x === 'object' && x !== null && !Array.isArray(x);
const fullmatch = (re: RegExp, s: unknown) => typeof s === 'string' && re.test(s);
const sha256 = (data: Buffer) => createHash('sha256').update(data).digest('hex');

function fail(msg: string): never {
	console.log('FAIL: ' + msg);
	process.exit(1);
}

// python's %g for the tolerance in the numeric check line
function fmtG(x: number): string {
	if (x === 0) return '0';
	const exp = Math.floor(Math.log10(Math.abs(x)));
	if (exp < -4 || exp >= 6) {
		const [mant, e] = x.toExponential(5).split('e');
		const ev = Number(e);
		return (
			mant.replace(/\.?0+$/, '') +
			'e' +
			(ev < 0 ? '-' : '+') +
			String(Math.abs(ev)).padStart(2, '0')
		);
	}
	return String(Number(x.toPrecision(6)));
}

// a path inside root with no symlinks on the way; returns the path when it is a regular file
function inside(root: string, rel: unknown): string | null {
	if (typeof rel !== 'string' || !rel || rel.startsWith('/') || rel.includes('..')) return null;
	let cur = root;
	for (const part of rel.split('/')) {
		if (!part) return null;
		cur = join(cur, part);
		const st = lstatSync(cur, { throwIfNoEntry: false });
		if (!st) return null;
		if (st.isSymbolicLink()) return null;
	}
	return statSync(cur).isFile() ? cur : null;
}

function image(root: string, rel: unknown, what: string): string {
	const p = inside(root, rel);
	if (!p || !(rel as string).endsWith('.mem'))
		fail(`${what} must be a .mem file inside the output directory, no symlinks`);
	const size = statSync(p).size;
	if (!(size >= 1 && size <= GIB)) fail(`${what} must be 1 byte to 1 GiB`);
	return p;
}

function moduleFile(root: string, rel: string, sha: string) {
	const p = join(root, rel);
	if (!lstatSync(p, { throwIfNoEntry: false })) return;
	if (!inside(root, rel)) fail(`${rel} must be a regular file inside the output directory`);
	const data = readFileSync(p);
	if (!data.subarray(0, 8).equals(MAGIC)) fail(`${rel} is not a WebAssembly module`);
	if (sha256(data) !== sha) fail(`${rel} does not match its sha256`);
}

function parseV1(root: string, m: J): string[] {
	if (!fullmatch(HEX, m.module_sha256)) fail('module_sha256 must be 64 lowercase hex characters');
	const b = m.boundaries;
	if (!Array.isArray(b) || !(b.length >= 1 && b.length <= 64))
		fail('boundaries must hold 1 to 64 entries');
	b.forEach((x: J, i: number) => image(root, isDict(x) ? x.file : null, `boundary ${i} file`));
	const pr = m.profile;
	if (pr !== undefined && pr !== null) {
		if (
			!isDict(pr) ||
			!inside(root, pr.file) ||
			!b.map((x: J) => x.seq).includes(pr.boundary)
		) {
			fail(
				'profile must name a counters file inside the output directory and a boundary seq'
			);
		}
	}
	return [m.module_sha256];
}

function parseV2(root: string, m: J): string[] {
	const mods = m.modules;
	if (!Array.isArray(mods) || !(mods.length >= 1 && mods.length <= 16))
		fail('modules must hold 1 to 16 entries');
	const ids: string[] = [];
	for (const x of mods) {
		if (!isDict(x) || !fullmatch(NAME, x.id) || !fullmatch(HEX, x.sha256)) {
			fail('each module needs an id ([A-Za-z0-9._-]) and a sha256');
		}
		if (ids.includes(x.id)) fail('module ids must be unique');
		ids.push(x.id);
	}
	if ('module_sha256' in m && m.module_sha256 !== mods[0].sha256) {
		fail("module_sha256 must equal the first module's sha256");
	}
	const mems = m.memories;
	if (!Array.isArray(mems) || !(mems.length >= 1 && mems.length <= 8))
		fail('memories must hold 1 to 8 entries');
	const kinds: Record<string, string> = {};
	for (const x of mems) {
		if (!isDict(x) || !fullmatch(NAME, x.id)) fail('each memory needs an id ([A-Za-z0-9._-])');
		if (x.id in kinds) fail('memory ids must be unique');
		if (!ids.includes(x.module)) fail("each memory's module must name one of the modules");
		const k = x.kind ?? 'guest';
		if (!['guest', 'counters', 'scaffold'].includes(k))
			fail('memory kind must be guest, counters or scaffold');
		kinds[x.id] = k;
	}
	if (!Object.values(kinds).includes('guest')) fail('at least one memory must be a guest memory');
	const b = m.boundaries;
	if (!Array.isArray(b) || !(b.length >= 1 && b.length <= 64))
		fail('boundaries must hold 1 to 64 entries');
	b.forEach((x: J, i: number) => {
		const files = isDict(x) ? x.files : null;
		if (!isDict(files)) fail(`boundary ${i} needs files keyed by memory id`);
		let g = 0;
		for (const [mid, rel] of Object.entries(files)) {
			if (!(mid in kinds) || typeof rel !== 'string')
				fail(`boundary ${i} names memory ${mid}, which is not declared`);
			if (kinds[mid] === 'scaffold') continue;
			if (kinds[mid] === 'guest') {
				image(root, rel, `boundary ${i} ${mid}`);
				g++;
			} else if (!inside(root, rel)) {
				fail(`boundary ${i} ${mid} must be a file inside the output directory`);
			}
		}
		if (!g) fail(`boundary ${i} needs at least one guest memory image`);
	});
	return mods.map((x: J) => x.sha256);
}

function recompute(root: string, m: J, adapters: string): string {
	const c = m.correctness;
	const cmp = c.compare;
	if (cmp !== 'sha256' && cmp !== 'numeric-tolerance') {
		return cmp === undefined || cmp === null ? 'self-reported' : 'structural, not recomputed';
	}
	const g = inside(join(adapters, m.adapter), c.golden);
	if (!g) fail(`golden file ${c.golden} is missing from the adapter directory`);
	const out = join(root, c.output);
	if (cmp === 'sha256') {
		const got = sha256(readFileSync(out));
		const want = readFileSync(g, 'utf8').trim().slice(0, 64);
		if (got !== want) fail(`output sha256 ${got} differs from the golden ${want}`);
		return 'verified (sha256)';
	}
	const a = JSON.parse(readFileSync(out, 'utf8'));
	const b = JSON.parse(readFileSync(g, 'utf8'));
	const tol = c.tolerance ?? 0;
	if (!Array.isArray(a) || !Array.isArray(b) || a.length !== b.length) {
		fail('output and golden must be number arrays of one length');
	}
	for (let i = 0; i < a.length; i++) {
		const x = a[i];
		const y = b[i];
		if (Math.abs(x - y) > tol * Math.max(1.0, Math.abs(y))) {
			fail(`output outside tolerance: ${x} against ${y}`);
		}
	}
	return `verified (numeric, tolerance ${fmtG(tol)})`;
}

function main() {
	let args = process.argv.slice(2);
	let adapters: string | null = null;
	if (args.length === 3 && args[0] === '--adapters') {
		adapters = args[1];
		args = args.slice(2);
	}
	if (args.length !== 1) {
		console.log('usage: check_manifest.ts [--adapters <ROOT/adapters>] <out-dir>');
		process.exit(2);
	}
	const root = realpathSync(args[0]);
	let m: J;
	try {
		m = JSON.parse(readFileSync(join(root, 'manifest.json'), 'utf8'));
	} catch (e) {
		fail(`manifest.json: ${(e as Error).message}`);
	}
	const v = m.version;
	if (v !== 1 && v !== 2) fail('version must be 1 or 2');
	for (const k of ['adapter', 'size', 'family', 'domain', 'provenance']) {
		if (typeof m[k] !== 'string' || !m[k]) fail(`${k} must be a non-empty string`);
	}
	if (!/^[A-Za-z0-9._-]{1,64}$/.test(m.adapter))
		fail('adapter id must be [A-Za-z0-9._-], at most 64 characters');
	if (!['s', 'm', 'l'].includes(m.size)) fail('size must be s, m or l');
	if (!PROVENANCE.has(m.provenance))
		fail(
			`provenance must be one of ${[...PROVENANCE]
				.sort()
				.map((p) => `'${p}'`)
				.join(', ')}`
		);
	if (!isDict(m.host) || typeof m.host.name !== 'string')
		fail('host must be an object with a name');
	const shas = v === 1 ? parseV1(root, m) : parseV2(root, m);
	let last = -1;
	m.boundaries.forEach((x: J, i: number) => {
		if (!Number.isInteger(x.seq) || x.seq <= last)
			fail(`boundary ${i}: seq must be an integer, strictly increasing`);
		last = x.seq;
		if (!fullmatch(NAME, x.name))
			fail(`boundary ${i}: name must be [A-Za-z0-9._-], at most 48 characters`);
	});
	const c = m.correctness;
	if (!isDict(c) || typeof c.ok !== 'boolean' || typeof c.check !== 'string') {
		fail('correctness must hold a boolean ok and a check description');
	}
	const cmp = c.compare;
	if (![undefined, null, 'sha256', 'numeric-tolerance', 'structural'].includes(cmp)) {
		fail('correctness.compare must be sha256, numeric-tolerance or structural');
	}
	if ('output' in c && !inside(root, c.output))
		fail('correctness.output must be a file inside the output directory');
	const gold = c.golden;
	if (
		gold !== undefined &&
		gold !== null &&
		(typeof gold !== 'string' || gold.startsWith('/') || gold.includes('..'))
	) {
		fail('correctness.golden must be a relative path inside the adapter directory');
	}
	if (
		(cmp === 'sha256' || cmp === 'numeric-tolerance') &&
		(!('output' in c) || gold === undefined || gold === null)
	) {
		fail('a sha256 or numeric-tolerance check needs correctness.output and correctness.golden');
	}
	if (!isDict(m.metrics)) fail('metrics must be an object');
	moduleFile(root, 'module.wasm', shas[0]);
	const ids = v === 1 ? ['main'] : m.modules.map((x: J) => x.id);
	ids.forEach((mid: string, i: number) => moduleFile(root, `modules/${mid}.wasm`, shas[i]));
	const q4 = cmp === 'sha256' || cmp === 'numeric-tolerance';
	let note = adapters
		? recompute(root, m, adapters)
		: q4
			? 'recomputable (pass --adapters to check it)'
			: 'self-reported: caps the run at Q2';
	// the engine takes ok as the adapter's verdict AND the recomputed match, so a stored false wins
	if (c.ok === false)
		note += '; stored ok is false: the engine ingests it as a failed run (Q2 or Q1)';
	const py = (b: boolean) => (b ? 'True' : 'False');
	console.log(
		`OK: ${m.adapter}/${m.size} v${v}, ${m.boundaries.length} boundaries, correctness ${py(c.ok)}, ${note}`
	);
}

main();
