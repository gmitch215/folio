// browser host: one locally served page in Chromium or Firefox.
// the page is driven by a driver module; capture is browser-capture.js (addInitScript); the result
// is checked against golden/<size>.sha256 with compare.ts, the same as the node adapters.
import { createHash } from 'node:crypto';
import { createReadStream, existsSync, mkdirSync, statSync, writeFileSync } from 'node:fs';
import { createServer } from 'node:http';
import { createRequire } from 'node:module';
import { extname, join, normalize } from 'node:path';
import { compareSha256 } from './compare.ts';

const TYPES = {
	'.js': 'text/javascript',
	'.mjs': 'text/javascript',
	'.wasm': 'application/wasm',
	'.html': 'text/html',
	'.png': 'image/png',
	'.ttf': 'font/ttf',
	'.json': 'application/json',
	'.svg': 'image/svg+xml',
	'.css': 'text/css'
};

// roots: [[url prefix, directory], ...]; a request outside its directory gets a 404
function serve(roots) {
	return createServer((req, res) => {
		const path = decodeURIComponent(new URL(req.url, 'http://h').pathname);
		const hit = roots.find(([prefix]) => path.startsWith(prefix));
		const file = hit && normalize(join(hit[1], path.slice(hit[0].length)));
		if (
			!hit ||
			!file.startsWith(hit[1] + '/') ||
			!existsSync(file) ||
			!statSync(file).isFile()
		) {
			res.writeHead(404).end();
			return;
		}
		res.writeHead(200, { 'content-type': TYPES[extname(file)] ?? 'application/octet-stream' });
		createReadStream(file).pipe(res);
	});
}

const launchers = {
	chromium: (pw) =>
		pw.chromium.launch({
			headless: true,
			chromiumSandbox: false,
			args: ['--disable-dev-shm-usage']
		}),
	firefox: (pw) => pw.firefox.launch({ headless: true })
};

// cfg: adapter, family, domain, provenance, check, notes, size, out, adapterDir, module (sha256),
// roots, driverPage, browser ('chromium' | 'firefox'), timeoutMs
export async function runPage(cfg) {
	const { size, out, adapterDir, browser: kind = 'chromium', timeoutMs = 900000 } = cfg;
	const t0 = performance.now();
	mkdirSync(join(out, 'mem'), { recursive: true });
	mkdirSync(join(out, 'out'), { recursive: true });

	const boundaries = [];
	const outputs = {};
	const parts = new Map();
	const shipped = {};
	let done = null;
	const onMsg = (m) => {
		if (m.k === 'module' && m.data === undefined) return;
		if (m.k === 'done') {
			done = m;
			return;
		}
		const key = `${m.k}:${m.seq ?? m.ext ?? m.sha ?? ''}`;
		const p = parts.get(key) ?? [];
		parts.set(key, p);
		p[m.idx] = Buffer.from(m.data, 'base64');
		if (p.length !== m.total) return;
		parts.delete(key);
		const buf = Buffer.concat(p);
		if (m.k === 'boundary') {
			const file = `mem/${String(m.seq).padStart(4, '0')}-${m.name}.mem`;
			writeFileSync(join(out, file), buf);
			boundaries.push({ seq: m.seq, name: m.name, file, t_ms: m.t_ms, ops: m.ops });
		} else if (m.k === 'module') {
			writeFileSync(join(out, 'module.wasm'), buf);
			shipped.sha = m.sha;
		} else if (m.k === 'output') {
			outputs[m.ext] = buf;
		}
	};

	const server = serve(cfg.roots);
	await new Promise((ok) => server.listen(0, '127.0.0.1', ok));
	const port = server.address().port;
	const pw = createRequire('/d/browser/index.js')('playwright-core');
	const browser = await launchers[kind](pw);
	const errors = [];
	let version = null;
	try {
		const context = await browser.newContext({
			serviceWorkers: 'block',
			viewport: { width: 800, height: 600 }
		});
		await context.exposeBinding('__folioSink', async (_src, m) => onMsg(m));
		await context.addInitScript(
			`globalThis.__folioTarget = ${JSON.stringify(cfg.module ?? null)};`
		);
		await context.addInitScript({ path: '/a/lib/js/browser-capture.js' });
		const page = await context.newPage();
		page.on('pageerror', (e) => errors.push(`pageerror: ${String(e.message).slice(0, 400)}`));
		page.on('console', (m) => {
			if (m.type() === 'error') errors.push(`console: ${m.text().slice(0, 400)}`);
		});
		await page.goto(`http://127.0.0.1:${port}${cfg.driverPage}?size=${size}`);
		await page.waitForFunction(() => globalThis.__folioFinished === true, null, {
			timeout: timeoutMs
		});
		version = browser.version();
	} finally {
		await browser.close();
		server.close();
	}

	if (!shipped.sha)
		throw new Error(`target module was never instantiated or shipped: ${errors.join(' | ')}`);
	if (cfg.module && cfg.module !== shipped.sha)
		throw new Error(`module sha256 ${shipped.sha} is not the pinned ${cfg.module}`);
	const pageOk = done?.ok === true;
	const [ext, buf] = Object.entries(outputs)[0] ?? [];
	let correctness;
	const golden = `golden/${size}.sha256`;
	if (ext && existsSync(join(adapterDir, golden))) {
		const c = compareSha256({ out, size, adapterDir, output: buf, check: cfg.check, ext });
		correctness = {
			ok: pageOk && c.ok,
			check: cfg.check,
			compare: 'sha256',
			output: c.output,
			golden: c.golden,
			expected: c.expected,
			got: c.got,
			page_ok: pageOk
		};
	} else {
		// no golden yet: the candidate goes to out/ for pinning; the run is self-reported (Q2 cap)
		let got = null;
		if (ext) {
			mkdirSync(join(out, 'out'), { recursive: true });
			writeFileSync(join(out, 'out', `result.${ext}`), buf);
			got = createHash('sha256').update(buf).digest('hex');
		}
		correctness = {
			ok: pageOk,
			check: cfg.check,
			page_ok: pageOk,
			compare: null,
			got_candidate: got
		};
	}

	const d = done?.metrics ?? {};
	const manifest = {
		version: 1,
		adapter: cfg.adapter,
		size,
		family: cfg.family,
		domain: cfg.domain,
		provenance: cfg.provenance,
		host: { name: kind, version: version },
		module_sha256: shipped.sha,
		boundaries,
		correctness,
		metrics: {
			input_bytes: d.input_bytes ?? 0,
			ops: boundaries.at(-1)?.ops ?? 0,
			wall_ms: Math.round(performance.now() - t0),
			cpu_ms: null,
			peak_pages: d.peak_pages ?? null,
			fuel: null,
			host_rss_peak: null,
			js_heap_used: d.js_heap_used ?? null
		},
		notes: cfg.notes
	};
	if (errors.length) manifest.page_errors = errors;
	writeFileSync(join(out, 'manifest.json'), JSON.stringify(manifest, null, '\t'));
	console.log(
		JSON.stringify({
			adapter: cfg.adapter,
			size,
			host: manifest.host,
			ok: correctness.ok,
			boundaries: boundaries.length
		})
	);
	return manifest;
}
