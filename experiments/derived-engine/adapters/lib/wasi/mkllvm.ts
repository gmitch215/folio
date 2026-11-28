// writes the LLVM test-suite adapters from the builds of recipes/llvm-progs.sh:
//   node mkllvm.ts <adapters-root> <build-out> <data-root> <lts-multisource> [id,...]
// For each program the run arguments come from the first candidate whose native stdout equals the suite's
// *.reference_output (the suite appends a trailing "exit 0" line; that line is dropped). The golden is the sha256 of
// the native stdout. Inputs are copied to <data-root>/<id>/ and mounted at /d/<id>; the guest cwd is that directory.
import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import {
	chmodSync,
	copyFileSync,
	cpSync,
	existsSync,
	mkdirSync,
	readFileSync,
	readdirSync,
	statSync,
	writeFileSync
} from 'node:fs';
import { tmpdir } from 'node:os';
import { basename, join, resolve } from 'node:path';

const [ADAPTERS, BUILD, DATA, LTS] = process.argv.slice(2, 6);
const ONLY = process.argv[6] ? process.argv[6].split(',') : null;

interface Prog {
	dir: string;
	ref: string;
	family: string;
	domain: string;
	file_out?: string;
	cands: [string[], string | null][];
}

// id: dir (under MultiSource), reference file, family, domain, candidate runs as (args, stdin) with names
// in the data directory; '/scratch/' is the guest's writable preopen (the native run maps it to a temp directory).
const PROGS: Record<string, Prog> = {
	'llvm-susan': {
		dir: 'Benchmarks/MiBench/automotive-susan',
		ref: 'automotive-susan.reference_output',
		family: 'MiBench automotive-susan',
		domain: 'image-processing',
		file_out: 'out.pgm',
		cands: [[['input_large.pgm', '/scratch/out.pgm', '-s'], null]]
	},
	'llvm-sha': {
		dir: 'Benchmarks/MiBench/security-sha',
		ref: 'security-sha.reference_output',
		family: 'MiBench security-sha',
		domain: 'security',
		cands: [[['input_large.asc'], null]]
	},
	'llvm-crc32': {
		dir: 'Benchmarks/MiBench/telecomm-CRC32',
		ref: 'telecomm-CRC32.reference_output',
		family: 'MiBench telecomm-CRC32',
		domain: 'telecom',
		cands: [[['large.pcm'], null]]
	},
	'llvm-rawcaudio': {
		dir: 'Benchmarks/mediabench/adpcm/rawcaudio',
		ref: 'rawcaudio.reference_output.little-endian',
		family: 'mediabench adpcm (rawcaudio)',
		domain: 'audio',
		cands: [[[], 'clinton.pcm']]
	},
	'llvm-rawdaudio': {
		dir: 'Benchmarks/mediabench/adpcm/rawdaudio',
		ref: 'rawdaudio.reference_output.little-endian',
		family: 'mediabench adpcm (rawdaudio)',
		domain: 'audio',
		cands: [[[], 'clinton.adpcm']]
	},
	'llvm-ks': {
		dir: 'Benchmarks/Ptrdist/ks',
		ref: 'ks.reference_output',
		family: 'Ptrdist ks',
		domain: 'graphs',
		cands: [
			[['KL-4.in'], null],
			[['KL-1.in'], null]
		]
	},
	'llvm-anagram': {
		dir: 'Benchmarks/Ptrdist/anagram',
		ref: 'anagram.reference_output',
		family: 'Ptrdist anagram',
		domain: 'text-processing',
		cands: [[['words', '2'], 'input.OUT']]
	},
	'llvm-bc': {
		dir: 'Benchmarks/Ptrdist/bc',
		ref: 'bc.reference_output',
		family: 'Ptrdist bc',
		domain: 'interpreters',
		cands: [[[], 'primes.b']]
	},
	'llvm-yacr2': {
		dir: 'Benchmarks/Ptrdist/yacr2',
		ref: 'yacr2.reference_output',
		family: 'Ptrdist yacr2',
		domain: 'eda',
		cands: [[['input2.in'], null]]
	},
	'llvm-8b10b': {
		dir: 'Benchmarks/VersaBench/8b10b',
		ref: '8b10b.reference_output',
		family: 'VersaBench 8b10b',
		domain: 'coding',
		cands: [
			[['input.txt', '2000'], null],
			[['input.txt', '20000'], null]
		]
	},
	'llvm-dbms': {
		dir: 'Benchmarks/VersaBench/dbms',
		ref: 'dbms.reference_output',
		family: 'VersaBench dbms',
		domain: 'databases',
		cands: [
			[['-i', 'dbms.train.in'], null],
			[['-i', 'dbms.ref.in'], null]
		]
	},
	'llvm-netbench-url': {
		dir: 'Benchmarks/Trimaran/netbench-url',
		ref: 'netbench-url.reference_output',
		family: 'Trimaran netbench-url',
		domain: 'networking',
		cands: [[['medium_inputs', '1400'], null]]
	},
	'llvm-burg': {
		dir: 'Applications/Burg',
		ref: 'burg.reference_output',
		family: 'Burg',
		domain: 'compilers',
		cands: [[[], 'sample.gr']]
	},
	'llvm-spiff': {
		dir: 'Applications/spiff',
		ref: 'spiff.reference_output',
		family: 'spiff',
		domain: 'text-processing',
		cands: [[['Sample.3', 'Sample.4'], null]]
	},
	'llvm-sibsim4': {
		dir: 'Applications/SIBsim4',
		ref: 'SIBsim4.reference_output',
		family: 'SIBsim4',
		domain: 'bioinformatics',
		cands: [
			[['-A4', 'x.fa', 'y.fa'], null],
			[['-A4', 'x-small.fa', 'y-small.fa'], null]
		]
	},
	'llvm-viterbi': {
		dir: 'Applications/viterbi',
		ref: 'viterbi.reference_output',
		family: 'viterbi',
		domain: 'coding',
		cands: [
			[['Dist_demux'], null],
			[['Dist_demux_small'], null]
		]
	},
	'llvm-aha': {
		dir: 'Applications/aha',
		ref: 'aha.reference_output',
		family: 'aha',
		domain: 'text-processing',
		cands: [[[], 'aha.c']]
	}
};

const sha256 = (data: Buffer | string) => createHash('sha256').update(data).digest('hex');
const md5 = (data: Buffer) => createHash('md5').update(data).digest('hex');
const pyStr = (s: string | null) => (s === null ? 'None' : `'${s}'`);
const pyList = (xs: string[]) => '[' + xs.map((x) => `'${x}'`).join(', ') + ']';
const pretty = (x: unknown) => JSON.stringify(x, null, '\t');

// the suite's build and data files; the same names copytree skips in the python original
const IGNORED = /(\.o|\.a|\.pdf)$|\.reference_output|^CMakeFiles$/;

function stage(id: string, d: string): string {
	// the program's directory (sources and inputs), plus the mediabench data directory for the adpcm programs
	const dst = join(DATA, id);
	if (!existsSync(dst)) {
		cpSync(d, dst, { recursive: true, filter: (src) => !IGNORED.test(basename(src)) });
	}
	if (id.startsWith('llvm-rawc') || id.startsWith('llvm-rawd')) {
		const md = join(LTS, 'Benchmarks/mediabench/adpcm/data');
		for (const f of readdirSync(md)) {
			if (f.startsWith('clinton')) copyFileSync(join(md, f), join(dst, f));
		}
	}
	return dst;
}

function runNative(id: string, bin: string, dst: string, args: string[], stdin: string | null) {
	const scratch = join(tmpdir(), 'h2-' + id);
	mkdirSync(scratch, { recursive: true });
	const argv = args.map((a) => a.replace('/scratch/', scratch + '/'));
	const input = stdin ? readFileSync(join(dst, stdin)) : undefined;
	const r = spawnSync(bin, argv, { cwd: dst, input, timeout: 600_000 });
	return { rc: r.status ?? -1, out: r.stdout ?? Buffer.alloc(0) };
}

function referenceBytes(d: string, name: string): Buffer {
	// the suite appends "exit <status>" after the program's output; the status is checked against the run
	const raw = readFileSync(join(d, name));
	const i = raw.lastIndexOf('exit ');
	if (i >= 0) {
		const tail = raw.subarray(i).toString('latin1').replace(/\n+$/, '');
		const tokens = tail.split(/\s+/).filter(Boolean);
		if (
			tokens.length >= 2 &&
			/^[0-9]+$/.test(tokens[1]) &&
			raw.subarray(i).filter((c) => c === 10).length === 1
		) {
			return raw.subarray(0, i);
		}
	}
	return raw;
}

function refExit(t: Prog, d: string): number {
	const last =
		readFileSync(join(d, t.ref)).toString('latin1').replace(/\n+$/, '').split('\n').pop() ?? '';
	return last.startsWith('exit ') ? Number(last.split(/\s+/)[1]) : 0;
}

function make(id: string, t: Prog): boolean {
	const d = join(LTS, t.dir);
	const dst = stage(id, d);
	const ref = referenceBytes(d, t.ref);
	const refText = ref.toString('latin1');
	let chosen: { args: string[]; stdin: string | null; rc: number; out: Buffer } | null = null;
	let rc = -1;
	let out = Buffer.alloc(0);
	for (const [args, stdin] of t.cands) {
		({ rc, out } = runNative(id, join(BUILD, id, 'prog.native'), dst, args, stdin));
		if (t.file_out) {
			// the suite hashes the output file (HashProgramOutput.sh): compare its md5 with the reference, golden is sha256
			const f = join(tmpdir(), 'h2-' + id, t.file_out);
			out = existsSync(f) ? readFileSync(f) : Buffer.alloc(0);
			if (rc === 0 && out.length && md5(out) === refText.trim().split(/\s+/)[0]) {
				chosen = { args, stdin, rc, out };
				break;
			}
			continue;
		}
		// a 32-hex reference is HashProgramOutput's md5 of stdout
		const trimmed = refText.trim();
		const hashed = trimmed.length === 32 && /^[0-9a-f]+$/.test(trimmed);
		if (
			(rc === 0 || refExit(t, d) === rc) &&
			((hashed && md5(out) === trimmed) || (!hashed && out.equals(ref)))
		) {
			chosen = { args, stdin, rc, out };
			break;
		}
	}
	if (!chosen) {
		console.log(
			'NO MATCH',
			id,
			`reference ${ref.length} bytes`,
			'last native rc/len',
			rc,
			out.length
		);
		return false;
	}
	const { args, stdin, out: chosenOut } = chosen;
	const dOut = join(ADAPTERS, id);
	mkdirSync(join(dOut, 'golden'), { recursive: true });
	copyFileSync(join(BUILD, id, 'prog.wasm'), join(dOut, 'module.wasm'));
	const msha = sha256(readFileSync(join(dOut, 'module.wasm')));
	writeFileSync(join(dOut, 'golden', 's.sha256'), sha256(chosenOut) + '\n');
	const inFiles = [
		...(stdin ? [`/d/${id}/${stdin}`] : []),
		...args
			.filter((a) => statSync(resolve(dst, a), { throwIfNoEntry: false })?.isFile())
			.map((a) => `/d/${id}/${a}`)
	];
	const inputBytes = inFiles.reduce((acc, f) => acc + statSync(join(dst, basename(f))).size, 0);
	const sz: Record<string, unknown> = {
		args,
		input_bytes: inputBytes || null,
		golden: 'golden/{size}.sha256'
	};
	if (inFiles.length) sz.progress = { on: 'read', fractions: [0.25, 0.5, 0.75], files: inFiles };
	const check =
		(t.file_out ? 'sha256 of the output file equals' : 'sha256 of stdout equals') +
		' the golden from the native gcc build of the same sources, which equals the suite reference output';
	const cfg: Record<string, unknown> = {
		id,
		family: t.family,
		domain: t.domain,
		provenance: 'source-built',
		module: '{dir}/module.wasm',
		module_sha256: msha,
		ship_module: true,
		source: 'llvm-test-suite',
		check,
		args: ['prog'],
		preopens: { '/': '/d/' + id, '/scratch': '/tmp/scratch' },
		mkdirs: ['/tmp/scratch'],
		golden: 'golden/{size}.sha256',
		sizes: { s: sz }
	};
	if (stdin) cfg.stdin = `/d/${id}/${stdin}`;
	if (t.file_out) cfg.observable = '/tmp/scratch/' + t.file_out;
	writeFileSync(join(dOut, 'config.json'), pretty(cfg));
	const runPath = join(dOut, 'run');
	writeFileSync(
		runPath,
		`#!/bin/sh\nexec node /a/lib/wasi/harness.ts /a/${id}/config.json "$@"\n`
	);
	chmodSync(runPath, 0o755);
	const adapter = {
		id,
		family: t.family,
		domain: t.domain,
		provenance: 'source-built',
		host: 'node',
		source: 'llvm-test-suite',
		module: { sha256: msha, path: 'module.wasm' },
		sizes: { s: { est_s: 20, est_mb: 200 } },
		boundaries: ['init', 'p25', 'p50', 'p75', 'done'],
		check,
		expected_q: 4,
		profile: false,
		notes:
			`LLVM test-suite ${t.dir} (${t.ref}), run as in the suite CMake (args ${args.join(' ') || '(none)'}, stdin ${stdin || '(none)'}). ` +
			'Golden: native gcc output, equal to the suite reference.'
	};
	writeFileSync(join(dOut, 'adapter.json'), pretty(adapter));
	console.log(
		'made',
		id,
		'args',
		pyList(args),
		'stdin',
		pyStr(stdin),
		'out bytes',
		chosenOut.length,
		'module sha',
		msha.slice(0, 12)
	);
	return true;
}

function main() {
	const ok: string[] = [];
	for (const [id, t] of Object.entries(PROGS)) {
		if (ONLY && !ONLY.includes(id)) continue;
		if (
			!existsSync(join(BUILD, id, 'prog.wasm')) ||
			!existsSync(join(BUILD, id, 'prog.native'))
		) {
			console.log('NOT BUILT', id);
			continue;
		}
		if (make(id, t)) ok.push(id);
	}
	console.log('adapters', ok.length, ok.join(' '));
}

main();
