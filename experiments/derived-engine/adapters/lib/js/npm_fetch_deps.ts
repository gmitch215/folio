// fetches a package and its runtime dependency closure into <dest>/node_modules (flat), each tarball
// integrity-checked and unpacked with tar only; versions come from `npm view` (registry metadata
// only, nothing installed or run); usage: node npm_fetch_deps.ts <pkg>[@spec] <dest> [skip,...]
import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { mkdirSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';

const UA = { 'User-Agent': 'wasm-corpus-fetch/1' };
const [start, dest, skipArg = ''] = process.argv.slice(2);
const skip = new Set(skipArg ? skipArg.split(',') : []);
const done: Record<string, unknown> = {};

function view(spec: string): Record<string, any> {
	const r = spawnSync(
		'npm',
		['view', spec, 'version', 'dist.tarball', 'dist.integrity', 'dependencies', '--json'],
		{ encoding: 'utf8' }
	);
	if (r.status !== 0) throw new Error(`npm view ${spec} failed`);
	const v = JSON.parse(r.stdout);
	return Array.isArray(v) ? v[v.length - 1] : v;
}

async function fetchPkg(spec: string): Promise<void> {
	const at = spec.lastIndexOf('@');
	const name = at > 0 ? spec.slice(0, at) : spec;
	if (name in done || skip.has(name)) return;
	const meta = view(spec);
	const r = await fetch(meta['dist.tarball'], {
		headers: UA,
		signal: AbortSignal.timeout(300_000)
	});
	if (!r.ok) throw new Error(`GET ${meta['dist.tarball']}: ${r.status}`);
	const data = Buffer.from(await r.arrayBuffer());
	const [algo, want] = meta['dist.integrity'].split(/-(.*)/s);
	if (createHash(algo).update(data).digest('base64') !== want)
		throw new Error('integrity mismatch ' + name);
	const d = join(dest, 'node_modules', name);
	mkdirSync(d, { recursive: true });
	const tgz = join(dest, 'node_modules', name.replace('/', '__') + '.tgz');
	writeFileSync(tgz, data);
	const tar = spawnSync(
		'tar',
		['-xzf', tgz, '-C', d, '--strip-components=1', '--no-same-owner', '--no-same-permissions'],
		{ stdio: 'inherit' }
	);
	if (tar.status !== 0) throw new Error('tar failed for ' + name);
	// a 0600 tarball entry under the directory's default ACL gets mask ---, which hides it from the daemon user
	const chmod = spawnSync('chmod', ['-R', 'u+rwX,go+rX', d], { stdio: 'inherit' });
	if (chmod.status !== 0) throw new Error('chmod failed for ' + name);
	done[name] = {
		version: meta.version,
		url: meta['dist.tarball'],
		bytes: data.length,
		integrity: meta['dist.integrity'],
		sha256: createHash('sha256').update(data).digest('hex')
	};
	console.log(name, meta.version, data.length);
	for (const [dep, range] of Object.entries(meta.dependencies ?? {}))
		await fetchPkg(`${dep}@${range}`);
}

await fetchPkg(start);
writeFileSync(join(dest, 'fetch-deps.json'), JSON.stringify(done, null, 1));
