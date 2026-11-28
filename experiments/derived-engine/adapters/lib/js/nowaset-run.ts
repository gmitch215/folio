// nowaset adapter entry: copies the hydrated package into tmpfs, runs its tests offline with the
// capture preload, then digests the TAP report and patches the manifest correctness block
// usage (from adapters/<id>/run): FOLIO_ADAPTER_DIR=<dir> node nowaset-run.ts --size s --out /out
import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import {
	closeSync,
	cpSync,
	existsSync,
	mkdirSync,
	openSync,
	readFileSync,
	readdirSync,
	writeFileSync
} from 'node:fs';
import { dirname, join } from 'node:path';

const args = process.argv.slice(2);
const arg = (k, d) => (args.includes(k) ? args[args.indexOf(k) + 1] : d);
const size = arg('--size', process.env.FOLIO_SIZE ?? 's');
const out = arg('--out', process.env.FOLIO_OUT ?? '/out');
const dir = process.env.FOLIO_ADAPTER_DIR;
const wl = JSON.parse(readFileSync(join(dir, 'workload.json'), 'utf8'));
const work = '/work'; // exec tmpfs (sandbox.sh); /tmp is noexec, so .bin shims and addons fail there
const pkg = join(work, 'pkg');
mkdirSync(join(out, 'out'), { recursive: true });
mkdirSync(work, { recursive: true });

// not -a: the source carries ACLs that tmpfs under the daemon's rootless userns rejects (EINVAL)
const cp = spawnSync('cp', ['-RP', wl.dir, pkg], {
	stdio: ['ignore', 'inherit', 'pipe'],
	encoding: 'utf8'
});
if (cp.status !== 0) {
	process.stderr.write(cp.stderr.slice(0, 2000));
	if (cp.stderr.includes('No space left on device')) {
		console.error('nowaset: the package with its node_modules does not fit in the work tmpfs');
		process.exit(4);
	}
	fail('copy of the package into tmpfs failed');
}

const report = join(work, 'report.tap');
const stderr = join(work, 'stderr.txt');
// no file holding the module means it is built at runtime; the capture then matches on sha256 alone
const modulePath = locateModule(pkg, wl.module_sha256);
const cfg = {
	adapter: wl.adapter,
	family: wl.family,
	domain: wl.domain,
	size,
	out,
	modulePath,
	sha256: wl.module_sha256,
	claim: join(work, 'claim'),
	check: wl.check,
	golden: `golden/${size}.sha256`,
	identity: wl.identity
};
const env = {
	PATH: process.env.PATH,
	HOME: '/tmp',
	CI: '1',
	NO_UPDATE_NOTIFIER: '1',
	npm_config_update_notifier: 'false',
	npm_config_audit: 'false',
	npm_config_fund: 'false',
	NODE_OPTIONS: '--import /a/lib/js/nowaset-preload.ts',
	FOLIO_NOWASET: JSON.stringify(cfg),
	FOLIO_MANIFEST_V: '2'
};
const fdOut = openSync(report, 'w');
const fdErr = openSync(stderr, 'w');
// the engine kills a run at est_s x 4 plus 30 s; stop the tests earlier so a hang ends as no capture (exit 4)
const estS = JSON.parse(readFileSync(join(dir, 'adapter.json'), 'utf8')).sizes[size].est_s;
const run = spawnSync(wl.cmd[0], wl.cmd.slice(1), {
	cwd: pkg,
	env,
	timeout: (estS * 4 - 60) * 1000,
	killSignal: 'SIGKILL',
	stdio: ['ignore', fdOut, fdErr]
});
closeSync(fdOut);
closeSync(fdErr);

const manifestPath = join(out, 'manifest.json');
if (!existsSync(manifestPath)) {
	for (const f of [report, stderr, join(work, 'claim')]) {
		if (existsSync(f)) cpSync(f, join(out, 'out', f.split('/').pop()));
	}
	console.error(
		`nowaset: no capture: the target module was not instantiated (test exit ${run.status}, signal ${run.signal})`
	);
	process.exit(4);
}

if (wl.reporter === 'jest-json' && !existsSync(join(work, 'jest.json')))
	fail(`the test command wrote no jest report (test exit ${run.status})`);
const text =
	wl.reporter === 'jest-json'
		? tapFromJest(readFileSync(join(work, 'jest.json'), 'utf8'))
		: readFileSync(report, 'utf8');
const digest = normalise(text);
const sha = createHash('sha256').update(digest).digest('hex');
writeFileSync(join(out, 'out', 'result.txt'), digest);
const goldenPath = join(dir, 'golden', `${size}.sha256`);
const expected = existsSync(goldenPath)
	? readFileSync(goldenPath, 'utf8').trim().slice(0, 64)
	: null;

const m = JSON.parse(readFileSync(manifestPath, 'utf8'));
m.correctness = {
	ok: expected === sha,
	check: wl.check,
	compare: 'sha256',
	output: 'out/result.txt',
	golden: `golden/${size}.sha256`,
	expected,
	got: sha
};
m.metrics = { ...m.metrics, test_exit: run.status, test_signal: run.signal ?? null };
writeFileSync(manifestPath, JSON.stringify(m, null, '\t'));
console.log(
	`tests exit ${run.status} signal ${run.signal} digest ${sha} golden ${expected === sha ? 'match' : expected ? 'DIFFERS' : 'absent'}`
);

// keeps the TAP outcome lines without their ids, timings or durations, sorted, so parallel runners
// (ava) and reporter ordering do not change the digest
function normalise(text) {
	const keep = [];
	for (const raw of text.split('\n')) {
		const l = raw
			.replace(/\s*#\s*time=\S+/g, '')
			.replace(/\s*\(\d+(\.\d+)?\s*m?s\)/g, '')
			.replace(/\s+\d+(\.\d+)?\s*m?s$/, '')
			.replace(/^(not )?ok \d+/, '$1ok')
			.trimEnd();
		if (
			/^(not )?ok\b/.test(l) ||
			/^# (tests|suites|pass|fail|cancelled|skipped|todo) \d+/.test(l)
		) {
			keep.push(l);
		}
	}
	return keep.sort().join('\n') + '\n';
}

// jest has no TAP reporter; its json report gives the same per-test outcome lines
function tapFromJest(text) {
	const j = JSON.parse(text);
	const lines = [];
	for (const f of j.testResults) {
		const name = f.name.replace(/^.*\/pkg\//, '');
		for (const a of f.assertionResults) {
			lines.push(`${a.status === 'passed' ? 'ok' : 'not ok'} - ${name} :: ${a.fullName}`);
		}
	}
	lines.push(
		`# tests ${j.numTotalTests}`,
		`# pass ${j.numPassedTests}`,
		`# fail ${j.numFailedTests}`
	);
	return lines.join('\n') + '\n';
}

// the .wasm file under dir with this sha256, else the module decoded from a base64 blob in a text file
// (expat-wasm and wawoff2 embed theirs); null when no file holds it. symlinks are never followed.
function locateModule(dir, sha) {
	const files = [...walk(dir)];
	for (const p of files) {
		if (
			p.endsWith('.wasm') &&
			createHash('sha256').update(readFileSync(p)).digest('hex') === sha
		)
			return p;
	}
	for (const p of files) {
		const text = readFileSync(p, 'latin1');
		if (!text.includes('AGFzbQ')) continue;
		for (const [blob] of text.matchAll(/AGFzbQ[A-Za-z0-9+/=]*/g)) {
			const bytes = Buffer.from(blob.slice(0, blob.length - (blob.length % 4)), 'base64');
			if (createHash('sha256').update(bytes).digest('hex') === sha) {
				const path = join(work, 'extracted', `${sha}.wasm`);
				mkdirSync(dirname(path), { recursive: true });
				writeFileSync(path, bytes);
				return path;
			}
		}
	}
	return null;
}

function* walk(dir) {
	for (const d of readdirSync(dir, { withFileTypes: true })) {
		if (d.name === '.git') continue;
		const p = join(dir, d.name);
		if (d.isDirectory()) yield* walk(p);
		else if (d.isFile()) yield p;
	}
}

function fail(msg) {
	console.error('nowaset: ' + msg);
	process.exit(3);
}
