// on paisley-park: node pilot.ts <pilot.json> [slug-filter,...]; per package: hydrate (one networked container),
// two offline sandbox runs (the first records the golden digest, the second must reproduce it), the
// checker with --adapters, and the changed Wasm pages between the first and last boundary.
// writes adapters-data/nowaset/status/<slug>.json; no deletes (fresh out dirs under scratch/g2)
import { spawnSync } from 'node:child_process';
import { existsSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';

const ROOT = process.env.DERIVED_ROOT;
if (!ROOT) throw new Error('DERIVED_ROOT is not set');
const ADP = ROOT + '/adapters';
const HERE = ADP + '/tools/nowaset';
const STATUS = ROOT + '/adapters-data/nowaset/status';
const SCRATCH = ROOT + '/scratch/g2';
const WASM_PAGE = 65536;
const ATTEMPTS = 2;

// python's repr of the values the progress line prints
const pyv = (x: unknown) =>
	x === undefined || x === null
		? 'None'
		: x === true
			? 'True'
			: x === false
				? 'False'
				: String(x);

function sh(args: string[]): [number, string] {
	const p = spawnSync(args[0], args.slice(1), { encoding: 'utf8' });
	return [p.status ?? -1, ((p.stdout ?? '') + (p.stderr ?? '')).slice(-1500)];
}

const slug = (name: string) => name.replaceAll('/', '__');

function manifest(out: string): any {
	const p = join(out, 'manifest.json');
	return existsSync(p) ? JSON.parse(readFileSync(p, 'utf8')) : null;
}

function changedPages(out: string, m: any): [number, number] {
	const files = m.boundaries.map((b: any) => b.files.heap);
	const a = readFileSync(join(out, files[0]));
	const b = readFileSync(join(out, files[files.length - 1]));
	const n = Math.max(a.length, b.length);
	let pages = 0;
	for (let o = 0; o < n; o += WASM_PAGE) {
		if (!a.subarray(o, o + WASM_PAGE).equals(b.subarray(o, o + WASM_PAGE))) pages++;
	}
	return [pages, Math.ceil(n / WASM_PAGE)];
}

function runOnce(aid: string, tag: string) {
	const out = SCRATCH + '/' + aid + '/' + tag + '-' + Math.floor(Date.now() / 1000);
	const [rc, log] = sh(['sh', ADP + '/tools/sandbox.sh', aid, 's', out]);
	return { out, exit: rc, log, m: manifest(out) };
}

// a package hydrated by an earlier pass keeps its node_modules; the install is not repeated
function reusable(name: string): boolean {
	const p = join(ROOT, 'adapters-data/nowaset/status', slug(name) + '.json');
	return (
		existsSync(p) &&
		JSON.parse(readFileSync(p, 'utf8')).hydrated === true &&
		existsSync(join(ROOT, 'adapters-data/nowaset/pkgs', slug(name), 'node_modules'))
	);
}

function pilotOne(p: any) {
	const name = p.package;
	const aid = 'nowaset-' + slug(name);
	const tool = p.install === 'yarn' ? 'yarn' : 'npm';
	const st: any = {
		package: name,
		adapter: aid,
		domain_guess: p.domain_guess,
		commit: p.commit,
		hydrated: false,
		install_log: null,
		attempts: []
	};
	for (let att = 1; att <= ATTEMPTS; att++) {
		const rec: any = { attempt: att };
		let hrc: number;
		let hlog: string;
		if (reusable(name)) {
			[hrc, hlog] = [0, 'reused: hydrated by an earlier run'];
		} else {
			[hrc, hlog] = sh(['sh', HERE + '/hydrate.sh', name, p.commit, tool]);
		}
		rec.hydrate_exit = hrc;
		rec.hydrate_log = hlog.slice(-400);
		st.attempts.push(rec);
		if (hrc !== 0) continue;
		st.hydrated = true;
		const r1 = runOnce(aid, 'clean1');
		rec.run1 = {
			sandbox_exit: r1.exit,
			captured: Boolean(r1.m),
			test_exit: r1.m?.metrics?.test_exit ?? null,
			out: r1.out,
			log: r1.log.slice(-400)
		};
		const golden = join(ADP, aid, 'golden', 's.sha256');
		if (r1.m && !existsSync(golden)) {
			mkdirSync(join(ADP, aid, 'golden'), { recursive: true });
			writeFileSync(golden, r1.m.correctness.got + '\n');
		}
		const r2 = runOnce(aid, 'check2');
		rec.run2 = {
			sandbox_exit: r2.exit,
			captured: Boolean(r2.m),
			out: r2.out,
			log: r2.log.slice(-400)
		};
		if (r2.m) {
			const c = r2.m.correctness;
			rec.run2.digest_matches_golden = c.ok;
			const [ckRc, ckOut] = sh([
				'node',
				ADP + '/tools/check_manifest.ts',
				'--adapters',
				ADP,
				r2.out
			]);
			rec.checker = ckOut.trim().slice(-300);
			rec.checker_ok = ckRc === 0;
			const [pc, total] = changedPages(r2.out, r2.m);
			rec.pages_changed_64k = pc;
			rec.wasm_pages_total = total;
			rec.q4_pages_ok = pc >= 16;
		}
		if (r2.m && r2.m.correctness.ok) break;
	}
	return st;
}

function main() {
	const pilot = JSON.parse(readFileSync(process.argv[2], 'utf8')).pilot;
	const only = process.argv[3] ? new Set(process.argv[3].split(',')) : null;
	mkdirSync(STATUS, { recursive: true });
	for (const p of pilot) {
		if (only && !only.has(slug(p.package))) continue;
		const st = pilotOne(p);
		writeFileSync(join(STATUS, slug(p.package) + '.json'), JSON.stringify(st, null, 1));
		const last = st.attempts.length ? st.attempts[st.attempts.length - 1] : {};
		console.log(
			p.package,
			'hydrated',
			pyv(st.hydrated),
			'r1',
			pyv(last.run1?.captured),
			'r2 ok',
			pyv(last.run2?.digest_matches_golden),
			'checker',
			pyv(last.checker_ok),
			'pages',
			pyv(last.pages_changed_64k)
		);
	}
}

main();
