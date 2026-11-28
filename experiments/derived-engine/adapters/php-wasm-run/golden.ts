import { execFileSync } from 'node:child_process';
import { readFileSync, readdirSync, writeFileSync } from 'node:fs';

const here = new URL('.', import.meta.url).pathname;
const params = JSON.parse(readFileSync(here + 'params.json', 'utf8'));
for (const [size, P] of Object.entries(params)) {
	const out = readdirSync(here + 'scripts')
		.sort()
		.map((f) => {
			const code = readFileSync(`${here}scripts/${f}`, 'utf8')
				.replace(/%N%/g, P.N)
				.replace(/%K%/g, P.K);
			return execFileSync('php', ['-d', 'memory_limit=2G'], { input: code })
				.toString()
				.trimEnd();
		});
	writeFileSync(`${here}golden/${size}.json`, JSON.stringify({ result: out.join('\n') }));
	console.log(size, 'done');
}
