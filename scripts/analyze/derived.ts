import { readFileSync, writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { writeManifest } from '../research/export.ts';

// Summarizes results/memory/derived-*/raw.jsonl into summary.json, then writes manifest.json.
// Run after each study's README exists (writeManifest requires it).

type Row = Record<string, any>;

const root = join(dirname(fileURLToPath(import.meta.url)), '..', '..', 'results', 'memory');

const read = (study: string, file = 'raw.jsonl'): Row[] =>
	readFileSync(join(root, study, file), 'utf8')
		.trim()
		.split('\n')
		.map((line) => JSON.parse(line));

const of = (rows: Row[], kind: string) => rows.filter((row) => row.kind === kind);

function median(values: number[]) {
	const sorted = [...values].sort((a, b) => a - b);
	const n = sorted.length;
	if (n === 0) return null;
	return n % 2 ? sorted[(n - 1) / 2]! : (sorted[n / 2 - 1]! + sorted[n / 2]!) / 2;
}

const numbers = (values: unknown[]) => values.filter((v): v is number => typeof v === 'number');

function extent(rows: Row[]) {
	const plan = of(rows, 'plan')[0]!;
	const readings = of(rows, 'reading');
	const bytes = (worker: string, arm: string) =>
		numbers(
			readings.filter((r) => r.worker === worker && r.arm === arm).map((r) => r.meterBytes)
		);
	const full = bytes('library', 'full');
	const small = bytes('library', 'extent');
	const idle = bytes('library', 'idle');
	const noop = bytes('noop', 'idle');
	const difference = (median(full) ?? 0) - (median(small) ?? 0);
	return {
		plan: {
			fullPages: plan.fullPages,
			extentPages: plan.extentPages,
			reductionBytes: plan.reductionBytes,
			checksHold: Object.values(plan.checks as Record<string, boolean>).every(Boolean)
		},
		meterBytes: {
			full: {
				n: full.length,
				median: median(full),
				min: Math.min(...full),
				max: Math.max(...full)
			},
			extent: {
				n: small.length,
				median: median(small),
				min: Math.min(...small),
				max: Math.max(...small)
			},
			libraryIdle: { n: idle.length, median: median(idle) },
			noopIdle: { n: noop.length, median: median(noop) }
		},
		fullMinusExtentBytes: difference,
		shareOfPlannedReduction: difference / plan.reductionBytes,
		exceededMemoryErrors: readings.reduce((n, r) => n + (r.exceededMemoryErrors ?? 0), 0),
		shaMatchesPlan:
			readings.filter((r) => r.arm === 'full').every((r) => r.sha256 === plan.fullSha256) &&
			readings.filter((r) => r.arm === 'extent').every((r) => r.sha256 === plan.extentSha256)
	};
}

function soak(rows: Row[]) {
	const samples = of(rows, 'sample');
	const final = of(rows, 'final')[0]!;
	const col = (key: string) => numbers(samples.map((r) => r[key]));
	const span = (values: number[]) => ({ min: Math.min(...values), max: Math.max(...values) });
	const live = samples.map((r) => r.rowsWritten - r.rowsDeleted);
	return {
		commits: final.commits,
		pages: final.pages,
		editsPerCommit: final.edits,
		samples: samples.length,
		finalRestoreExact: final.exact,
		rssBytes: span(col('rss')),
		heapUsedBytes: span(col('heapUsed')),
		codecMemoryBytes: span(col('codecMemory')),
		persistUsedBytes: span(col('persistUsed')),
		liveRows: span(live),
		compactions: samples.at(-1)!.compactions,
		worstCommitMs: Math.max(...col('worstCommitMs')),
		node: final.node
	};
}

function codec(rows: Row[]) {
	const f1 = of(rows, 'f1')[0]!;
	const f3 = of(rows, 'f3');
	const limits = f3[0]!.limits as {
		decodeMedianUs: number;
		decodeP99Us: number;
		encodeMedianUs: number;
	};
	return {
		f1: {
			pages: f1.pages,
			gate: f1.gate,
			mismatches: Object.values(f1.mismatches as Record<string, number>).reduce(
				(n, v) => n + v,
				0
			),
			ties: f1.ties,
			members: f1.histogram,
			libraryBytes: f1.bytes.libBytes,
			nativeMinimumBytes: f1.bytes.nativeMinBytes
		},
		f3: f3.map((r) => ({
			build: r.build,
			pages: r.pages,
			decodeMedianUs: r.decode.medianUs,
			decodeP99Us: r.decode.p99Us,
			encodeMedianUs: r.encode.medianUs,
			encodeP99Us: r.encode.p99Us,
			meetsLimits:
				r.decode.medianUs <= limits.decodeMedianUs &&
				r.decode.p99Us <= limits.decodeP99Us &&
				r.encode.medianUs <= limits.encodeMedianUs
		})),
		limits
	};
}

function owner(rows: Row[]) {
	const plain: Record<string, number> = {};
	for (const r of of(rows, 'plain')) {
		const means = (r.runs as { meanMsPerRequest: number }[]).map((x) => x.meanMsPerRequest);
		plain[r.trace] = means.reduce((a, b) => a + b, 0) / means.length;
	}
	const mib = 1048576;
	const configs = of(rows, 'config').map((r) => ({
		trace: r.trace,
		set: r.file,
		arm: r.arm,
		chunkBytes: r.chunkBytes,
		budget: r.budget,
		residentMiB: r.residentBytes / mib,
		storedMiB: r.storedBytes / mib,
		faultsP50: r.faultsP50,
		addedMsP50: r.addedMsP50,
		addedMsP90: r.addedMsP90,
		addedOverPlainP50: plain[r.trace] ? r.addedMsP50 / plain[r.trace]! : null,
		addedOverPlainP90: plain[r.trace] ? r.addedMsP90 / plain[r.trace]! : null,
		dirtyEvictionShare: r.totals.dirtyEvictionShare,
		writtenPageMismatches: r.exact.mismatchWritten,
		untouchedPageMismatches: r.exact.mismatchUntouched,
		repeatWriteBackShare: r.absorb ? r.absorb.absorbable / r.absorb.writes : null
	}));
	return {
		plainMeanMsPerRequest: plain,
		configs,
		writtenPageMismatches: configs.reduce((n, c) => n + c.writtenPageMismatches, 0)
	};
}

function checkpoints(rows: Row[]) {
	const segments = of(rows, 'segment');
	const family = (chain: string) =>
		chain.startsWith('gmux-')
			? 'gmux'
			: chain.includes('varbase')
				? 'varbase'
				: 'php (drupal and thunder)';
	const byRun = new Map<string, Row[]>();
	for (const r of segments) byRun.set(r.run, [...(byRun.get(r.run) ?? []), r]);
	const sum = (list: Row[], key: string) => list.reduce((n, r) => n + (r[key] ?? 0), 0);
	const ratios = (list: Row[], plain: Row[], key: string) => {
		const byChain = new Map<string, { a: number; c: number }>();
		for (const r of list) {
			const base = plain.find((p) => p.segment === r.segment)!;
			const e = byChain.get(r.chain) ?? { a: 0, c: 0 };
			e.a += base[key];
			e.c += r[key];
			byChain.set(r.chain, e);
		}
		const perChain = [...byChain.values()].map((e) => e.a / e.c);
		return {
			byteWeighted:
				sum(
					plain.filter((p) => list.some((r) => r.segment === p.segment)),
					key
				) / sum(list, key),
			chainMedian: median(perChain),
			chainMin: Math.min(...perChain),
			chains: perChain.length
		};
	};
	const runs: Record<string, unknown> = {};
	for (const [run, list] of byRun) {
		if (run === 'run5') continue;
		const plain = list.filter((r) => r.config === 'A');
		const configs: Record<string, unknown> = {};
		for (const config of [...new Set(list.map((r) => r.config))]) {
			if (config === 'A') continue;
			const mine = list.filter((r) => r.config === config);
			const fams: Record<string, unknown> = {};
			for (const f of new Set(mine.map((r) => family(r.chain)))) {
				const part = mine.filter((r) => family(r.chain) === f);
				fams[f] = {
					segments: part.length,
					stored: ratios(part, plain, 'storedBytes').byteWeighted,
					written: ratios(part, plain, 'writtenBytes').byteWeighted
				};
			}
			configs[config] = {
				settings: {
					maxChain: mine[0]!.maxChain,
					maxBloat: mine[0]!.maxBloat,
					zstdLevel: mine[0]!.zstdLevel
				},
				segments: mine.length,
				storedVersusPlain: ratios(mine, plain, 'storedBytes'),
				writtenVersusPlain: ratios(mine, plain, 'writtenBytes'),
				families: fams,
				restoresExact: mine.every((r) => {
					const [ok, n] = String(r.exact).split('/').map(Number);
					return ok === n;
				}),
				commitMsMedianOfMedians: median(numbers(mine.map((r) => r.commitMs?.median))),
				commitMsMax: Math.max(...numbers(mine.map((r) => r.commitMs?.max))),
				restoreMsMax: Math.max(...numbers(mine.map((r) => r.restoreMs?.max))),
				segmentsWithCommitMedianOverOneSecond: mine.filter((r) => r.commitMs?.median > 1000)
					.length
			};
		}
		runs[run] = configs;
	}
	const depth = segments.filter((r) => r.run === 'run5')[0];
	const byDepth: Record<string, number[]> = {};
	if (depth)
		(depth.perCheckpoint.deltaRows as number[]).forEach((rowsAt, i) => {
			(byDepth[rowsAt] ??= []).push(depth.perCheckpoint.restoreMs[i]);
		});
	const strategies = of(rows, 'gmux-strategy');
	const machine = of(rows, 'gmux-machine')[0];
	return {
		segments: new Set(segments.map((r) => r.segment)).size,
		chains: new Set(segments.map((r) => r.chain)).size,
		runs,
		gmuxMachine: machine
			? {
					memoryBytes: machine.memoryBytes,
					moduleImageBytes: machine.moduleImageBytes,
					exact: machine.exact,
					continuation: machine.continuation,
					bytes: Object.fromEntries(
						[...new Set(strategies.map((r) => r.checkpoint))].map((c) => [
							c,
							Object.fromEntries(
								strategies
									.filter((r) => r.checkpoint === c)
									.map((r) => [r.strategy, r.bytes])
							)
						])
					)
				}
			: null,
		restoreMsByDeltaRows: Object.fromEntries(
			Object.entries(byDepth).map(([k, v]) => [k, { n: v.length, median: median(v) }])
		)
	};
}

function references(rows: Row[]) {
	const pooled = of(rows, 'pooled');
	const arms = ['G0', 'G1', 'G2', 'G3', 'G4'] as const;
	const modes = [...new Set(pooled.map((r) => r.mode))];
	return {
		rule: 'pooled total over pooled baseline at most 0.90',
		modes: Object.fromEntries(
			modes.map((mode) => [
				mode,
				Object.fromEntries(
					pooled
						.filter((r) => r.mode === mode)
						.map((r) => [
							r.group,
							{
								images: r.images,
								ratios: Object.fromEntries(arms.map((a) => [a, r[`${a}pooled`]])),
								met: Object.fromEntries(
									arms.map((a) => [a, r[`${a}pooled`] <= 0.9])
								)
							}
						])
				)
			])
		)
	};
}

function pager(rows: Row[]) {
	const runs = of(rows, 'run');
	const keys = [...new Set(runs.map((r) => `${r.shape}|${r.which}|${r.n}|${r.pool}`))];
	const cells = keys.map((key) => {
		const group = runs.filter((r) => `${r.shape}|${r.which}|${r.n}|${r.pool}` === key);
		const first = group[0]!;
		const ms = numbers(group.map((r) => r.ms));
		return {
			shape: first.shape,
			arm: first.arm,
			n: first.n,
			poolMiB: first.which === 'tiered' ? first.pool : null,
			runs: group.length,
			outputs: [...new Set(group.map((r) => r.output))],
			msMedian: median(ms),
			msMin: Math.min(...ms),
			msMax: Math.max(...ms),
			logicalMiB: first.logicalMiB,
			physicalMiB: first.physicalMiB,
			storeMiB: first.storeMiB,
			peakStoreMiB: first.peakStoreMiB,
			hardFaults: first.hard,
			writebacks: first.writebacks,
			spillWrites: first.extra?.spillWrites ?? null,
			spillReads: first.extra?.spillReads ?? null
		};
	});
	const sizes = [...new Set(cells.map((c) => c.n))];
	const exactAt = Object.fromEntries(
		sizes.map((n) => [
			n,
			new Set(cells.filter((c) => c.n === n).flatMap((c) => c.outputs)).size === 1
		])
	);
	return {
		runs: runs.length,
		cells,
		sameOutputAtEachSize: exactAt,
		moduleBytes: Object.fromEntries(of(rows, 'module').map((r) => [r.shape, r.bytes]))
	};
}

const STUDIES: Record<string, (rows: Row[]) => unknown> = {
	'derived-pager': pager,
	'derived-references': references,
	'derived-checkpoints': checkpoints,
	'derived-owner': owner,
	'derived-codec': codec,
	'derived-extent': extent,
	'derived-soak': soak
};

for (const [study, summarize] of Object.entries(STUDIES)) {
	writeFileSync(
		join(root, study, 'summary.json'),
		`${JSON.stringify(summarize(read(study)), null, 2)}\n`
	);
	writeManifest(join(root, study));
}
