import { readFileSync, readdirSync, writeFileSync } from 'node:fs';
import vm from 'node:vm';

const here = new URL('.', import.meta.url).pathname;
const params = JSON.parse(readFileSync(here + 'params.json', 'utf8'));
for (const [size, P] of Object.entries(params)) {
	const out = readdirSync(here + 'scripts')
		.sort()
		.map((f) => {
			const code = readFileSync(`${here}scripts/${f}`, 'utf8')
				.replace(/%N%/g, P.N)
				.replace(/%FIB%/g, P.FIB);
			return `${f}=${vm.runInNewContext(code)}`;
		});
	writeFileSync(`${here}golden/${size}.json`, JSON.stringify({ result: out.join('\n') }));
	console.log(size, 'done');
}
