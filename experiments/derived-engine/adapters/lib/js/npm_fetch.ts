// fetches one npm package version, checks dist.integrity and unpacks it with tar only
// usage: node npm_fetch.ts <package> <version|latest> <dest-dir>
// writes <dest-dir>/pkg/ and <dest-dir>/fetch.json (url, size, integrity); never runs package code
import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { mkdirSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';

const UA = { 'User-Agent': 'wasm-corpus-fetch/1' };

async function get(url: string): Promise<Buffer> {
	const r = await fetch(url, { headers: UA, signal: AbortSignal.timeout(120_000) });
	if (!r.ok) throw new Error(`GET ${url}: ${r.status}`);
	return Buffer.from(await r.arrayBuffer());
}

function run(cmd: string, args: string[]) {
	const r = spawnSync(cmd, args, { stdio: 'inherit' });
	if (r.status !== 0) throw new Error(`${cmd} failed: ${r.status}`);
}

const [pkg, reqVer, dest] = process.argv.slice(2);
const meta = JSON.parse(
	(
		await get('https://registry.npmjs.org/' + encodeURIComponent(pkg).replace('%40', '@'))
	).toString()
);
const ver = reqVer === 'latest' ? meta['dist-tags'].latest : reqVer;
const d = meta.versions[ver].dist;
const data = await get(d.tarball);
const [algo, want] = d.integrity.split(/-(.*)/s);
if (createHash(algo).update(data).digest('base64') !== want)
	throw new Error(`integrity mismatch for ${pkg}@${ver}`);
mkdirSync(join(dest, 'pkg'), { recursive: true });
const tgz = join(dest, 'pkg.tgz');
writeFileSync(tgz, data);
run('tar', [
	'-xzf',
	tgz,
	'-C',
	join(dest, 'pkg'),
	'--strip-components=1',
	'--no-same-owner',
	'--no-same-permissions'
]);
// a 0600 tarball entry under the directory's default ACL gets mask ---, which hides it from the daemon user
run('chmod', ['-R', 'u+rwX,go+rX', join(dest, 'pkg')]);
const rec = {
	package: pkg,
	version: ver,
	url: d.tarball,
	bytes: data.length,
	integrity: d.integrity,
	sha256: createHash('sha256').update(data).digest('hex')
};
writeFileSync(join(dest, 'fetch.json'), JSON.stringify(rec, null, 1));
console.log(JSON.stringify(rec));
