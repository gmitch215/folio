// runs one wasi module under node:wasi and snapshots memory 0 at boundaries
// FOLIO_PROFILE_MODULE (profile jobs) swaps in the instrumented module and dumps the counter memory at
// every boundary; unset, the run is the plain module
// usage: node harness.ts <config.json> --size <s|m|l> --out <dir>
// boundary sources: stdout marker lines "@@FOLIO:<name>[:<ops>]", fractions of bytes read or written,
// the folio.boundary(seq) import, and proc_exit
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';
import { WASI } from 'node:wasi';

const argv = process.argv.slice(2);
const cfgPath = path.resolve(argv[0]);
let size = process.env.FOLIO_SIZE || 's';
let out = process.env.FOLIO_OUT || '/out';
for (let i = 1; i < argv.length; i++) {
	if (argv[i] === '--size') size = argv[++i];
	else if (argv[i] === '--out') out = argv[++i];
}
const cfg = JSON.parse(fs.readFileSync(cfgPath, 'utf8'));
const here = path.dirname(cfgPath);
const sub = (s) => s.replaceAll('{size}', size).replaceAll('{dir}', here);
const sz = cfg.sizes?.[size];
if (!sz) throw new Error('size ' + size + ' not configured');
const fail = (m) => {
	console.error('harness: ' + m);
	process.exit(3);
};

if (cfg.fuzz) {
	const { runFuzz } = await import('./fuzz.ts');
	await runFuzz({ cfg, cfgPath, size, sz, out });
	process.exit(0);
}

const sha = (b) => crypto.createHash('sha256').update(b).digest('hex');
const modPath = sub(sz.module || cfg.module);
const modBytes = fs.readFileSync(modPath);
const moduleSha = sha(modBytes);
const profPath = process.env.FOLIO_PROFILE_MODULE || null;
const compileBytes = profPath ? fs.readFileSync(profPath) : modBytes;
let counters = null;
let profile = null;
if (
	(sz.module_sha256 || cfg.module_sha256) &&
	(sz.module_sha256 || cfg.module_sha256) !== moduleSha
)
	fail('module sha mismatch ' + moduleSha);

const preopens = {};
for (const [g, h] of Object.entries(cfg.preopens || {})) preopens[g] = sub(h);
const args = [...(cfg.args || []), ...(sz.args || [])].map(sub);
const env = {};
for (const [k, v] of Object.entries({ ...(cfg.env || {}), ...(sz.env || {}) })) env[k] = sub(v);
env.FOLIO_SIZE = size;

fs.mkdirSync(path.join(out, 'mem'), { recursive: true });
for (const d of cfg.mkdirs || []) fs.mkdirSync(sub(d), { recursive: true });
const stdoutTo = cfg.stdout_to ? fs.openSync(sub(cfg.stdout_to), 'w') : undefined;
const stderrTo = cfg.stderr_to ? fs.openSync(sub(cfg.stderr_to), 'w') : undefined;
const stdinFd = cfg.stdin ? fs.openSync(sub(cfg.stdin), 'r') : undefined;
const wasi = new WASI({
	version: 'preview1',
	args,
	env,
	preopens,
	returnOnExit: true,
	...(stdinFd !== undefined ? { stdin: stdinFd } : {})
});
const imp = wasi.wasiImport;

let inst;
let seq = 0;
let ops = 0;
const boundaries = [];
const t0 = performance.now();
let peakBytes = 0;
const mem = () => inst.exports.memory;
function snap(name, o) {
	if (boundaries.length >= 64) return;
	if (boundaries.some((b) => b.name === name)) return;
	const buf = mem().buffer;
	peakBytes = Math.max(peakBytes, buf.byteLength);
	const file = 'mem/' + String(seq).padStart(4, '0') + '-' + name + '.mem';
	fs.writeFileSync(path.join(out, file), new Uint8Array(buf));
	boundaries.push({ seq, name, file, t_ms: +(performance.now() - t0).toFixed(1), ops: o ?? ops });
	if (counters) {
		const cfile = file.replace(/\.mem$/, '.counters');
		const cb = new Uint8Array(counters.buffer);
		fs.writeFileSync(path.join(out, cfile), cb);
		const nsites = Number(new DataView(cb.buffer, cb.byteOffset).getBigUint64(16 << 20, true));
		profile = { file: cfile, nsites, boundary: seq };
	}
	seq++;
}

// stdout and stderr go through here so marker lines can trigger snapshots
const outChunks = [];
const errChunks = [];
let pending = '';
const MARK = '@@FOLIO:';
function onStdout(buf) {
	pending += buf.toString('latin1');
	let i;
	while ((i = pending.indexOf('\n')) >= 0) {
		const line = pending.slice(0, i + 1);
		pending = pending.slice(i + 1);
		if (line.startsWith(MARK)) {
			const [name, o] = line.slice(MARK.length).trim().split(':');
			snap(name, o === undefined ? undefined : Number(o));
		} else outChunks.push(Buffer.from(line, 'latin1'));
	}
}
function flushPending() {
	if (!pending.length) return;
	if (pending.startsWith(MARK)) onStdout(Buffer.from('\n'));
	else {
		outChunks.push(Buffer.from(pending, 'latin1'));
		pending = '';
	}
}
const origWrite = imp.fd_write;
imp.fd_write = (fd, iovs, n, nw) => {
	if (fd !== 1 && fd !== 2) {
		const r = origWrite(fd, iovs, n, nw);
		if (r === 0 && sz.progress?.on === 'write') progress(fd, nw);
		return r;
	}
	const dv = new DataView(mem().buffer);
	const parts = [];
	let total = 0;
	for (let i = 0; i < n; i++) {
		const p = dv.getUint32(iovs + 8 * i, true);
		const l = dv.getUint32(iovs + 8 * i + 4, true);
		parts.push(Buffer.from(new Uint8Array(mem().buffer, p, l)));
		total += l;
	}
	dv.setUint32(nw, total, true);
	const b = Buffer.concat(parts);
	if (fd === 1 && stdoutTo !== undefined) fs.writeSync(stdoutTo, b);
	else if (fd === 1) onStdout(b);
	else if (stderrTo !== undefined) fs.writeSync(stderrTo, b);
	else if (errChunks.length < 64) errChunks.push(b);
	return 0;
};

let bytes = 0;
let nextFrac = 0;
let readCalls = 0;
const fracs = (sz.progress?.fractions || cfg.progress?.fractions || []).slice();
let total = sz.progress?.total;
if (total === undefined && sz.progress?.files)
	total = sz.progress.files.map(sub).reduce((a, f) => a + fs.statSync(f).size, 0);
function progress(fd, ptr) {
	const n = new DataView(mem().buffer).getUint32(ptr, true);
	bytes += n;
	ops = bytes;
	while (nextFrac < fracs.length && total && bytes >= fracs[nextFrac] * total) {
		snap('p' + Math.round(fracs[nextFrac] * 100));
		nextFrac++;
		break;
	}
}
const origRead = imp.fd_read;
imp.fd_read = (fd, iovs, n, nr) => {
	const r = origRead(fd, iovs, n, nr);
	if (r !== 0) return r;
	if (sz.progress?.on === 'read' || (cfg.progress?.on === 'read' && !sz.progress?.on)) {
		if (readCalls++ === 0 && fracs.length) snap('init');
		progress(fd, nr);
	}
	return r;
};
if (cfg.init_on_open) {
	const origOpen = imp.path_open;
	imp.path_open = (...a) => {
		snap('init');
		return origOpen(...a);
	};
}
const origExit = imp.proc_exit;
imp.proc_exit = (code) => {
	flushPending();
	snap('done');
	return origExit(code);
};

const names = cfg.boundary_names || [];
const module = await WebAssembly.compile(compileBytes);
inst = await WebAssembly.instantiate(module, {
	wasi_snapshot_preview1: imp,
	folio: { boundary: (s) => snap(names[s] ?? 'b' + s) },
	bench: { start: () => snap('start'), end: () => snap('end') }
});
if (profPath) {
	counters = inst.exports.__folio_counters;
	if (!(counters instanceof WebAssembly.Memory))
		fail('instrumented module exports no __folio_counters');
}
let code;
const cpu0 = process.cpuUsage();
try {
	code = wasi.start(inst);
} catch (e) {
	errChunks.push(Buffer.from('trap: ' + (e && e.stack ? e.stack : e)));
	code = -1;
}
const wallMs = performance.now() - t0;
const cpu = process.cpuUsage(cpu0);
flushPending();
snap('done');
peakBytes = Math.max(peakBytes, mem().buffer.byteLength);
try {
	if (stdinFd !== undefined) fs.closeSync(stdinFd);
} catch {}
try {
	if (stderrTo !== undefined) fs.closeSync(stderrTo);
} catch {}
try {
	if (stdoutTo !== undefined) fs.closeSync(stdoutTo);
} catch {}

// correctness: the observable result is written to out/<file> and compared by sha256 with the
// hex in the pinned golden file, which the engine recomputes
const stdoutBuf = Buffer.concat(outChunks);
const obsPath = cfg.observable ? sub(cfg.observable) : cfg.stdout_to ? sub(cfg.stdout_to) : null;
const obsBuf = obsPath
	? fs.existsSync(obsPath)
		? fs.readFileSync(obsPath)
		: Buffer.alloc(0)
	: stdoutBuf;
const obsName = obsPath ? path.basename(obsPath) : 'stdout.txt';
fs.mkdirSync(path.join(out, 'out'), { recursive: true });
fs.writeFileSync(path.join(out, 'out', obsName), obsBuf);
const goldRel = sub(sz.golden || cfg.golden);
const want = fs.readFileSync(path.join(here, goldRel), 'utf8').trim().split(/\s+/)[0];
const got = sha(obsBuf);
const ok = code === 0 && got === want;
if (cfg.ship_module) fs.copyFileSync(modPath, path.join(out, 'module.wasm'));
const ru = process.resourceUsage();
const manifest = {
	version: 1,
	adapter: cfg.id,
	size,
	family: cfg.family,
	domain: cfg.domain,
	provenance: cfg.provenance,
	host: { name: 'node', version: process.version },
	module_sha256: moduleSha,
	boundaries,
	correctness: {
		ok,
		check: cfg.check,
		compare: 'sha256',
		output: 'out/' + obsName,
		golden: goldRel,
		expected: want,
		got,
		exit_code: code,
		...(ok ? {} : { stderr_tail: Buffer.concat(errChunks).toString('latin1').slice(-2000) })
	},
	metrics: {
		input_bytes: sz.input_bytes ?? total ?? null,
		ops: boundaries.length ? boundaries[boundaries.length - 1].ops : 0,
		wall_ms: +wallMs.toFixed(1),
		cpu_ms: +((cpu.user + cpu.system) / 1000).toFixed(1),
		peak_pages: Math.ceil(peakBytes / 65536),
		fuel: null,
		host_rss_peak: ru.maxRSS * 1024,
		js_heap_used: process.memoryUsage().heapUsed
	}
};
if (profile) {
	// the engine reads the site count (profile.nsites) from version 2 manifests only
	manifest.profile = profile;
	manifest.version = 2;
	manifest.modules = [{ id: 'main', sha256: moduleSha, role: 'app' }];
	manifest.memories = [
		{ id: 'heap', module: 'main', index: 0, kind: 'guest', shared: false },
		{ id: 'counters', module: 'main', index: 1, kind: 'counters', shared: false }
	];
	for (const b of boundaries) {
		b.files = { heap: b.file, counters: b.file.replace(/\.mem$/, '.counters') };
		delete b.file;
	}
	manifest.identity = { application_family: cfg.family, workload: cfg.id };
	delete manifest.module_sha256;
}
fs.writeFileSync(path.join(out, 'manifest.json'), JSON.stringify(manifest, null, '\t'));
if (!ok) console.error('correctness failed: ' + JSON.stringify(manifest.correctness));
process.exit(0);
