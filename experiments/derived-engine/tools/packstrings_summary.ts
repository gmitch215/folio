#!/usr/bin/env node
// Summarise a `derived p4 packstrings` JSON: per chain class, median and range of each ratio.
import { readFileSync } from 'node:fs';

interface Image {
	chain: string;
	coverage: number;
	uniform_run_bytes: number;
	bytes: number;
	coded_spec_over_b1: number;
	coded_spec_over_b2_19: number;
	coded_with_gap: number;
	b2_zstd19: number;
}

interface Doc {
	images: Image[];
	top_artifacts: { artifact: string; id: string; matched_bytes: number }[];
}

function chainClass(name: string): string {
	for (const prefix of ['drupal-peaks', 'thunder-peaks', 'thunder-warm']) {
		if (name.startsWith(prefix)) return prefix;
	}
	return name;
}

function median(values: number[]): number {
	const s = [...values].sort((a, b) => a - b);
	const mid = s.length >> 1;
	return s.length % 2 ? s[mid] : (s[mid - 1] + s[mid]) / 2;
}

function spread(values: number[], digits: number): string {
	const med = median(values);
	return `${med.toFixed(digits)} (${Math.min(...values).toFixed(digits)}-${Math.max(...values).toFixed(digits)})`;
}

function main(argv: string[]): number {
	if (argv.length !== 2) {
		process.stderr.write('usage: packstrings_summary.ts <packstrings.json>\n');
		return 1;
	}
	const doc = JSON.parse(readFileSync(argv[1], 'utf8')) as Doc;
	const groups = new Map<string, Image[]>();
	for (const r of doc.images) {
		const k = chainClass(r.chain);
		groups.set(k, [...(groups.get(k) ?? []), r]);
	}
	console.log(
		'| class | images | coverage | uniform share | coded/B1 | coded/B2-19 | coded+gap/B2-19 |'
	);
	console.log('| --- | --- | --- | --- | --- | --- | --- |');
	for (const name of [...groups.keys()].sort()) {
		const rs = groups.get(name) ?? [];
		const cov = rs.map((r) => r.coverage);
		const uni = rs.map((r) => r.uniform_run_bytes / r.bytes);
		const b1 = rs.map((r) => r.coded_spec_over_b1);
		const b2 = rs.map((r) => r.coded_spec_over_b2_19);
		const gap = rs.map((r) => r.coded_with_gap / r.b2_zstd19);
		console.log(
			`| ${name} | ${rs.length} | ${spread(cov, 4)} | ${spread(uni, 4)} | ${spread(b1, 4)} ` +
				`| ${spread(b2, 4)} | ${spread(gap, 4)} |`
		);
	}
	console.log();
	console.log('| artifact | matched bytes |');
	console.log('| --- | --- |');
	for (const t of doc.top_artifacts) {
		console.log(`| ${t.artifact} (id ${t.id}) | ${t.matched_bytes} |`);
	}
	return 0;
}

process.exitCode = main(process.argv.slice(1));
