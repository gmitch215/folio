// Thunder distribution on Drupflare's production php8.3 glue: the drupflare-site driver and request flow
// over the staged Thunder site. The transcript (status, redirect and normalised body sha256 per step) must
// equal the native php -S transcript pinned in golden/s.sha256.
import { randomBytes } from 'node:crypto';
import { copyFileSync, mkdirSync, readdirSync, readFileSync } from 'node:fs';
import { join } from 'node:path';
import { openPhp, phpRun, setPasswords, transport } from '/a/drupflare-site/lib/driver.ts';
import { runFlow } from '/a/drupflare-thunder/lib/flow.ts';
import { Capture } from '/a/lib/js/capture.ts';

const here = new URL('.', import.meta.url).pathname;
const glue = '/d/drupflare-site';
const data = '/d/drupflare-thunder';
const work = '/tmp/drupflare-thunder';

// the capture hooks WebAssembly.instantiate, so it must exist before the glue loads
const cap = await Capture.fromArgs({
	adapter: 'drupflare-thunder',
	family: 'drupflare',
	domain: 'cms',
	provenance: 'production',
	modulePath: `${glue}/web/runtime/php8.3-worker.mjs.wasm`,
	v2: true,
	shipModule: true,
	notes: 'Thunder distribution (out/site, drupflare glue modules added) on the php8.3-worker glue from drupflare worker/vendor/static-free-v1; golden is the native php -S transcript'
});

mkdirSync(work, { recursive: true });
copyFileSync(`${data}/db/site.sqlite`, `${work}/site.sqlite`);
const h = await openPhp({
	dataRoot: glue,
	drupalRoot: `${data}/site/docroot`,
	dbPath: `${work}/site.sqlite`
});

// gin_toolbar caches "is gin active" in a function static, and this instance serves every request in one
// process, so the anonymous front page (false) would stick for the logged-in pages; php -S starts each
// request clean. serve.php clears drupal_static before each request, which restores that.
const ginToolbar = '/drupal/modules/contrib/gin_toolbar/gin_toolbar.module';
const ginSource = h.php.FS.readFile(ginToolbar, { encoding: 'utf8' });
if (!ginSource.includes('static $gin_activated;'))
	throw new Error('gin_toolbar static anchor missing');
h.php.FS.writeFile(
	ginToolbar,
	ginSource.replace('static $gin_activated;', '$gin_activated = &drupal_static(__FUNCTION__);')
);

// composer's autoloader resolves its paths from dirname(vendor), so the guest also needs /docroot (the
// Thunder tree names its web root that way); both names point at the same tree
copyTree(h.php, `${data}/site/vendor`, '/vendor');
h.php.FS.symlink('/drupal', '/docroot');

// the native arm preloads this stub (lib/native.ts prepend); set-passwords boots the kernel before any request
// does, and Thunder's boot reaches the fiber path that the stub stands in for (getcontext abort without it)
await phpRun(h.php, "<?php require_once '/shim/stub.php';");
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

// same walk as the driver's loadTree, for the vendor tree the driver does not load
function copyTree(php, hostDir, guestDir) {
	php.FS.mkdir(guestDir);
	for (const ent of readdirSync(hostDir, { withFileTypes: true })) {
		const from = join(hostDir, ent.name);
		const to = `${guestDir}/${ent.name}`;
		if (ent.isDirectory()) copyTree(php, from, to);
		else if (ent.isFile()) php.FS.writeFile(to, readFileSync(from));
	}
}
