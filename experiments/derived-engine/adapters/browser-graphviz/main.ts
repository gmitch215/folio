import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { runPage } from '../lib/js/browser-host.ts';

const here = import.meta.dirname;
const meta = JSON.parse(readFileSync(join(here, 'adapter.json'), 'utf8'));
const a = process.argv.slice(2);
const arg = (k, d) => (a.includes(k) ? a[a.indexOf(k) + 1] : d);
const data = meta.data ?? meta.id;

await runPage({
	adapter: meta.id,
	family: meta.family,
	domain: meta.domain,
	provenance: meta.provenance,
	check: meta.check,
	notes: meta.notes,
	size: arg('--size', process.env.FOLIO_SIZE ?? 's'),
	out: arg('--out', process.env.FOLIO_OUT ?? '/out'),
	browser: arg('--browser', meta.browser ?? 'chromium'),
	timeoutMs: 600000,
	adapterDir: here,
	module: meta.module.sha256 || null,
	roots: [
		['/app/', `/d/${data}`],
		['/drv/', join(here, 'page')],
		['/in/', '/d/inputs'],
		['/lib/', '/a/lib/js']
	],
	driverPage: '/drv/index.html'
});
