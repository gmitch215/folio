#!/usr/bin/env node
// Inflate every member of a Drupflare pack into raw.bin and raw.tsv (name, offset, length).
// Each member is an independent raw deflate stream (fflate inflateSync in cartridge lazy-fs.ts).
import { closeSync, mkdirSync, openSync, readFileSync, writeSync } from 'node:fs';
import { join } from 'node:path';
import { inflateRawSync } from 'node:zlib';

interface Entry {
	p: string;
	o: number;
	c: number;
	l: number;
	s?: boolean;
}

function fail(msg: string): never {
	process.stderr.write(msg + '\n');
	process.exit(1);
}

function main(argv: string[]): number {
	if (argv.length !== 4) {
		process.stderr.write('usage: pack_raw.ts <core.pf.bin> <core.pf.json> <out-dir>\n');
		return 1;
	}
	const [blobPath, indexPath, outDir] = argv.slice(1);
	const blob = readFileSync(blobPath);
	const entries = JSON.parse(readFileSync(indexPath, 'utf8')) as Entry[];
	mkdirSync(outDir, { recursive: true });
	let total = 0;
	const out = openSync(join(outDir, 'raw.bin'), 'w');
	const tsv = openSync(join(outDir, 'raw.tsv'), 'w');
	for (const e of entries) {
		const name = e.p;
		if (name.includes('\t') || name.includes('\n')) {
			fail(`member name has a tab or newline: ${JSON.stringify(name)}`);
		}
		const member = blob.subarray(e.o, e.o + e.c);
		let raw: Buffer;
		if (e.s) {
			raw = member;
		} else {
			try {
				raw = inflateRawSync(member);
			} catch {
				fail(`member ${JSON.stringify(name)}: deflate stream did not end`);
			}
		}
		if (raw.length !== e.l) {
			fail(`member ${JSON.stringify(name)}: inflated ${raw.length} B, index says ${e.l} B`);
		}
		writeSync(tsv, `${name}\t${total}\t${raw.length}\n`);
		writeSync(out, raw);
		total += raw.length;
	}
	closeSync(out);
	closeSync(tsv);
	process.stdout.write(`members ${entries.length} raw_bytes ${total}\n`);
	return 0;
}

process.exitCode = main(process.argv.slice(1));
