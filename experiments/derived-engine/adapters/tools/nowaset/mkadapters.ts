// on the Mac: node mkadapters.ts <pilot.json> <repo adapters dir>; writes nowaset-<slug>/ for each package
// (adapter.json, run, workload.json); the module is located by sha256 at run time
import { chmodSync, mkdirSync, readFileSync, statSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';

const REPORTERS: Record<string, [string[], string]> = {
	mocha: [['--reporter', 'tap', '--exit'], 'tap'],
	ava: [['--tap'], 'tap'],
	jest: [['--json', '--outputFile=/work/jest.json', '--forceExit'], 'jest-json']
};
const RUN =
	'#!/bin/sh\nd=$(cd "$(dirname "$0")" && pwd)\nexport FOLIO_ADAPTER_DIR="$d"\nexec node /a/lib/js/nowaset-run.ts "$@"\n';

const slug = (name: string) => name.replaceAll('/', '__');
const pretty = (x: unknown) => JSON.stringify(x, null, '\t');

function main() {
	const [pilotFile, adapters] = process.argv.slice(2, 4);
	const pilot = JSON.parse(readFileSync(pilotFile, 'utf8')).pilot;
	for (const p of pilot) {
		const aid = 'nowaset-' + slug(p.package);
		if (aid.length > 64) throw new Error(aid);
		const d = join(adapters, aid);
		mkdirSync(d, { recursive: true });
		const infras: string[] = p.test_infras;
		let args: string[] = [];
		let rep = 'none';
		for (const k of Object.keys(REPORTERS)) {
			if (infras.includes(k)) {
				[args, rep] = REPORTERS[k];
				break;
			}
		}
		const cmd = ['npm', 'run', 'test', ...(args.length ? ['--', ...args] : [])];
		const check =
			'sha256 of the normalised test outcomes (' +
			(rep !== 'none' ? rep : 'exit status only, no machine reporter') +
			') equals the golden recorded from a clean offline run';
		const wl = {
			adapter: aid,
			family: p.package,
			domain: p.domain_guess,
			identity: { application_family: p.package, workload: aid, commit: p.commit },
			dir: '/d/nowaset/pkgs/' + slug(p.package),
			module_sha256: p.module_sha256,
			cmd,
			reporter: rep,
			check
		};
		writeFileSync(join(d, 'workload.json'), pretty(wl));
		const a = {
			id: aid,
			family: p.package,
			domain: p.domain_guess,
			provenance: 'npm',
			host: 'node',
			module: { sha256: p.module_sha256, path: p.module_path || '' },
			sizes: { s: { est_s: 120, est_mb: 500 } },
			boundaries: ['instantiate', 'done'],
			check,
			expected_q: 3,
			profile: false,
			notes:
				'NoWaSet (ICSE 2026) package at pinned commit ' +
				p.commit +
				'; test command ' +
				cmd.join(' ') +
				'; single size, the tests do not scale with size; domain is a keyword guess'
		};
		writeFileSync(join(d, 'adapter.json'), pretty(a) + '\n');
		const rp = join(d, 'run');
		writeFileSync(rp, RUN);
		chmodSync(rp, statSync(rp).mode | 0o111);
		console.log(aid, rep, cmd.join(' '));
	}
}

main();
