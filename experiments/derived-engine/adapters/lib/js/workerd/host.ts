// node driver for a workerd adapter: writes the config, runs workerd, collects the images
// the adapter's worker (workerFile) answers GET /run?size=<s|m|l> with
// { correctness, metrics } JSON and posts each boundary to env.sink through worker-sink.js
import { execFileSync, spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { createServer, request } from 'node:http';
import { join, relative } from 'node:path';
import { compareSha256 } from '../compare.ts';

const sha256 = (b) => createHash('sha256').update(b).digest('hex');
const here = new URL('.', import.meta.url).pathname;

async function freePort() {
	return new Promise((res) => {
		const s = createServer().listen(0, '127.0.0.1', () => {
			const p = s.address().port;
			s.close(() => res(p));
		});
	});
}

// workerd's own cpu time and peak rss from /proc
function procStats(pid) {
	try {
		const f = readFileSync(`/proc/${pid}/stat`, 'utf8').split(') ')[1].split(' ');
		const hwm = /VmHWM:\s+(\d+) kB/.exec(readFileSync(`/proc/${pid}/status`, 'utf8'));
		return {
			cpu_ms: Math.round(((+f[11] + +f[12]) / 100) * 1000),
			rss: hwm ? +hwm[1] * 1024 : 0
		};
	} catch {
		return { cpu_ms: 0, rss: 0 };
	}
}

function get(port, path) {
	return new Promise((res, rej) => {
		request({ host: '127.0.0.1', port, path, method: 'GET' }, (r) => {
			const c = [];
			r.on('data', (d) => c.push(d));
			r.on('end', () => res({ status: r.statusCode, body: Buffer.concat(c).toString() }));
		})
			.on('error', rej)
			.end();
	});
}

// meta: adapter family domain provenance modulePath size out; workerFile, extra modules
// [{ name, type: 'esModule'|'commonJsModule'|'json'|'text'|'wasm', path }], moduleName (wasm module
// name the worker imports for the target module)
export async function runWorkerd(meta) {
	const workerd = process.env.FOLIO_WORKERD ?? 'workerd';
	const out = meta.out;
	const tmp = join(process.env.TMPDIR ?? '/tmp', `folio-workerd-${process.pid}`);
	mkdirSync(join(out, 'mem'), { recursive: true });
	mkdirSync(tmp, { recursive: true });
	const bytes = readFileSync(meta.modulePath);
	const sha = sha256(bytes);
	const profile = process.env.FOLIO_PROFILE_MODULE || null;
	const wasmPath = profile ?? meta.modulePath;
	const t0 = performance.now();
	const boundaries = [];
	let profileInfo = null;
	const sinkPort = await freePort();
	const httpPort = await freePort();
	const sink = createServer((req, res) => {
		const u = new URL(req.url, 'http://x');
		const c = [];
		req.on('data', (d) => c.push(d));
		req.on('end', () => {
			const t_ms = Math.round((performance.now() - t0) * 10) / 10;
			const seq = Number(u.searchParams.get('seq'));
			const name = u.searchParams.get('name');
			const base = `mem/${String(seq).padStart(4, '0')}-${name}`;
			const body = Buffer.concat(c);
			if (u.pathname === '/mem') {
				writeFileSync(join(out, base + '.mem'), body);
				boundaries.push({
					seq,
					name,
					file: base + '.mem',
					t_ms,
					ops: Number(u.searchParams.get('ops'))
				});
			} else if (u.pathname === '/counters') {
				writeFileSync(join(out, base + '.counters'), body);
				const nsites =
					body.byteLength >= (16 << 20) + 8 ? Number(body.readBigUInt64LE(16 << 20)) : 0;
				profileInfo = { file: base + '.counters', nsites, boundary: seq };
			}
			res.end('ok');
		});
	});
	await new Promise((r) => sink.listen(sinkPort, '127.0.0.1', r));

	const mods = [
		['worker', 'esModule', meta.workerFile],
		['worker-sink.js', 'esModule', join(here, 'worker-sink.js')],
		[meta.moduleName ?? 'target.wasm', 'wasm', wasmPath],
		...(meta.modules ?? []).map((m) => [m.name, m.type, m.path])
	];
	const cfg = `using Workerd = import "/workerd/workerd.capnp";
const config :Workerd.Config = (
  services = [
    (name = "main", worker = (
      compatibilityDate = "2026-01-01",
      compatibilityFlags = ["nodejs_compat"],
      modules = [
${mods.map(([n, t, p]) => `        (name = ${JSON.stringify(n)}, ${t} = embed ${JSON.stringify(relative(tmp, p))}),`).join('\n')}
      ],
      bindings = [(name = "sink", service = "sink")],
    )),
    (name = "sink", external = (address = "127.0.0.1:${sinkPort}", http = ())),
  ],
  sockets = [(name = "http", address = "127.0.0.1:${httpPort}", http = (), service = "main")],
);
`;
	writeFileSync(join(tmp, 'config.capnp'), cfg);
	const version = execFileSync(workerd, ['--version']).toString().trim();
	// workerd refuses to start without a CA bundle and the sandbox image has none
	const env = { ...process.env, SSL_CERT_FILE: join(here, 'ca.pem') };
	const child = spawn(workerd, ['serve', join(tmp, 'config.capnp')], {
		env,
		stdio: ['ignore', 'pipe', 'pipe']
	});
	let log = '';
	child.stdout.on('data', (d) => (log += d));
	child.stderr.on('data', (d) => (log += d));
	let up = false;
	for (let i = 0; i < 100 && !up; i++) {
		try {
			up = (await get(httpPort, '/ping')).status === 200;
		} catch {
			await new Promise((r) => setTimeout(r, 100));
		}
	}
	if (!up) {
		child.kill();
		sink.close();
		throw new Error('workerd did not start: ' + log.slice(-2000));
	}
	const t1 = performance.now();
	const r = await get(httpPort, `/run?size=${meta.size}`);
	const proc = procStats(child.pid);
	child.kill();
	sink.close();
	if (r.status !== 200)
		throw new Error(
			`worker failed (${r.status}): ${r.body.slice(0, 2000)}\n${log.slice(-2000)}`
		);
	const res = JSON.parse(r.body);
	const cmp = compareSha256({
		out,
		size: meta.size,
		adapterDir: meta.adapterDir,
		output: res.output,
		check: meta.check
	});
	boundaries.sort((a, b) => a.seq - b.seq);
	const manifest = {
		version: 1,
		adapter: meta.adapter,
		size: meta.size,
		family: meta.family,
		domain: meta.domain,
		provenance: meta.provenance,
		host: { name: 'workerd', version },
		module_sha256: sha,
		boundaries,
		correctness: { ...cmp, ok: cmp.ok && res.extra_ok !== false },
		metrics: {
			input_bytes: 0,
			ops: boundaries.at(-1)?.ops ?? 0,
			wall_ms: Math.round(performance.now() - t1),
			cpu_ms: proc.cpu_ms,
			peak_pages: 0,
			fuel: null,
			host_rss_peak: proc.rss,
			js_heap_used: 0,
			...res.metrics
		}
	};
	if (profileInfo) manifest.profile = profileInfo;
	if (meta.shipModule) writeFileSync(join(out, 'module.wasm'), bytes);
	writeFileSync(join(out, 'manifest.json'), JSON.stringify(manifest, null, '\t'));
	return manifest;
}
