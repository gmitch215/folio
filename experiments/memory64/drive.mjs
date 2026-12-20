import { appendFileSync, mkdirSync } from 'node:fs';
import { join } from 'node:path';

// node drive.mjs <out dir>; PROBE_URL is the deployed worker, ARMS limits the arms, for example "a0,a1"
const base = process.env.PROBE_URL;
if (!base) throw new Error('set PROBE_URL to the deployed probe worker');
const out = process.argv[2] ?? 'runs';
mkdirSync(out, { recursive: true });
const arms = (process.env.ARMS ?? 'c0,d0,d1,e0,e1,a0,a1,b0,b1').split(',');

for (const arm of arms) {
	const probe = arm[0];
	const touch = arm[1] === '1' ? 1 : 0;
	const file = join(out, `${arm}.ndjson`);
	const started = Date.now();
	let last = '';
	let failure = '';
	try {
		const response = await fetch(`${base}/?probe=${probe}&touch=${touch}`, {
			signal: AbortSignal.timeout(180000)
		});
		failure = response.ok ? '' : `http ${response.status}`;
		const reader = response.body.getReader();
		const decoder = new TextDecoder();
		for (;;) {
			const { done, value } = await reader.read();
			if (done) break;
			const chunk = decoder.decode(value, { stream: true });
			appendFileSync(file, chunk);
			last = (last + chunk).split('\n').filter(Boolean).at(-1) ?? last;
		}
	} catch (error) {
		failure = `${error.name}: ${error.message}`;
	}
	const record = { arm, ms: Date.now() - started, failure, last };
	appendFileSync(join(out, 'arms.jsonl'), JSON.stringify(record) + '\n');
	console.log(JSON.stringify(record));
}
