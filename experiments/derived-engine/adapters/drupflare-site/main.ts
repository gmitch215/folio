// Drupflare site on the production php8.3 glue: one PHP instance, one sqlite copy, the request flow of
// lib/flow.ts. The transcript (status, redirect and normalised body sha256 per step) must equal the
// native php -S transcript pinned in golden/s.sha256.
import { randomBytes } from 'node:crypto';
import { copyFileSync, mkdirSync } from 'node:fs';
import { openPhp, setPasswords, transport } from '/a/drupflare-site/lib/driver.ts';
import { runFlow } from '/a/drupflare-site/lib/flow.ts';
import { Capture } from '/a/lib/js/capture.ts';

const here = new URL('.', import.meta.url).pathname;
const data = '/d/drupflare-site';

// the capture hooks WebAssembly.instantiate, so it must exist before the glue loads
const cap = await Capture.fromArgs({
	adapter: 'drupflare-site',
	family: 'drupflare',
	domain: 'cms',
	provenance: 'production',
	modulePath: `${data}/web/runtime/php8.3-worker.mjs.wasm`,
	v2: true,
	shipModule: true,
	notes: 'php8.3-worker glue from drupflare worker/vendor/static-free-v1; drupal-pristine with the article recipe; golden is the native php -S transcript'
});

const work = '/tmp/drupflare-site';
mkdirSync(work, { recursive: true });
// sizes m and l run on a copy of the database with more nodes (db/site-<size>.sqlite) and a higher php memory limit
const size = cap.meta.size;
const sized = size !== 's';
copyFileSync(`${data}/db/site${sized ? `-${size}` : ''}.sqlite`, `${work}/site.sqlite`);
const h = await openPhp({
	dataRoot: data,
	drupalRoot: `${data}/drupal-pristine`,
	dbPath: `${work}/site.sqlite`,
	memoryLimit: sized ? '2G' : '512M'
});
const users = { tester: randomBytes(16).toString('hex'), admin: randomBytes(16).toString('hex') };
await setPasswords(h, { folio_tester: users.tester, folio_admin: users.admin });
cap.boundary('boot');

const send = transport(h);
let requests = 0;
const counted = (args) => {
	requests++;
	return send(args);
};
const { lines } = await runFlow(counted, {
	users,
	size,
	boundary: (name) => cap.boundary(name, { ops: requests })
});

const transcript = lines.join('\n') + '\n';
const correctness = cap.compare(
	transcript,
	here,
	'per-step status, redirect and normalised body sha256 equal the native php -S transcript',
	'txt'
);
cap.finish({ correctness, metrics: { input_bytes: 0, ops: requests } });
