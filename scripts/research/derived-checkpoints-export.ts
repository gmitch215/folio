import { readdirSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';

// node scripts/research/derived-checkpoints-export.ts out.jsonl run-name=run-directory...
// Joins the per-segment files of each checkpoint-chain run into one row per segment and runner,
// without the host paths the run files carry.
const [out, ...runs] = process.argv.slice(2);
if (!out || runs.length === 0)
	throw new Error('usage: derived-checkpoints-export.ts out.jsonl run-name=run-directory...');

const rows: string[] = [];
for (const spec of runs) {
	const [name, directory] = spec.split('=');
	if (!name || !directory) throw new Error(`bad run ${spec}`);
	for (const file of readdirSync(directory)
		.filter((f) => f.endsWith('.json'))
		.sort()) {
		const segment = JSON.parse(readFileSync(join(directory, file), 'utf8')) as Record<
			string,
			any
		>;
		for (const runner of segment.runners)
			rows.push(
				JSON.stringify({
					kind: 'segment',
					run: name,
					segment: segment.label,
					chain: segment.chain,
					images: segment.images,
					rawBytes: segment.rawBytes,
					moduleSha256: segment.module?.sha256 ?? null,
					moduleAgreement: segment.module?.agreement ?? null,
					baselines: segment.baselines,
					...runner
				})
			);
	}
}
writeFileSync(out, `${rows.join('\n')}\n`);
console.log(`${rows.length} rows`);
