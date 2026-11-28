// native reference for the golden: php -S serving a fresh copy of the staged tree, driven by flow.ts.
// usage: node native.ts <php-bin> <run-root> <port> <stub.php> <transcript-out> [body-dir|-] [size]
// the users' passwords are random per run and go to php on stdin; they never touch a file.
// REQUEST_TIME is pinned to the wasm driver's value so dates in the bodies agree across transports.
import { spawn, spawnSync } from 'node:child_process';
import { randomBytes } from 'node:crypto';
import { copyFileSync, mkdirSync, openSync, writeFileSync } from 'node:fs';
import { createConnection } from 'node:net';
import { join } from 'node:path';
import { runFlow, sha256 } from './flow.ts';

const [phpBin, root, port, stub, outPath, bodyArg, size = 's'] = process.argv.slice(2);
const bodyDir = bodyArg && bodyArg !== '-' ? bodyArg : undefined;
const base = `http://127.0.0.1:${port}`;
const users = { tester: randomBytes(16).toString('hex'), admin: randomBytes(16).toString('hex') };
const pw = { root, users: { folio_tester: users.tester, folio_admin: users.admin } };
// sizes m and l post and render bodies of megabytes; both arms raise the same limits
const big = size !== 's';
const PHP_FLAGS = [
	'-d',
	`memory_limit=${big ? '2G' : '512M'}`,
	'-d',
	'display_errors=1',
	'-d',
	'error_reporting=E_ALL',
	...(big ? ['-d', 'post_max_size=1G'] : [])
];

copyFileSync(
	new URL('./set-passwords.php', import.meta.url).pathname,
	join(root, 'set-passwords.php')
);
writeFileSync(
	join(root, 'native-prepend.php'),
	`<?php
$_SERVER['REQUEST_TIME'] = 1800000000;
$_SERVER['REQUEST_TIME_FLOAT'] = 1800000000.0;
require_once '${stub}';
`
);
const prepend = ['-d', `auto_prepend_file=${join(root, 'native-prepend.php')}`];

const setup = spawnSync(phpBin, [...PHP_FLAGS, ...prepend, 'set-passwords.php', 'php://stdin'], {
	cwd: root,
	input: JSON.stringify(pw),
	encoding: 'utf8'
});
if (setup.status !== 0) throw new Error(`set-passwords failed: ${setup.stderr.slice(0, 400)}`);

const serverLog = openSync(`${outPath}.server.log`, 'w');
const server = spawn(phpBin, [...PHP_FLAGS, ...prepend, '-S', `127.0.0.1:${port}`, 'index.php'], {
	cwd: root,
	stdio: ['ignore', 'ignore', serverLog]
});
try {
	// a tcp connect, not an http request: any request boots drupal and warms its caches
	const listening = () =>
		new Promise((res) => {
			const s = createConnection(Number(port), '127.0.0.1');
			s.on('connect', () => {
				s.destroy();
				res(true);
			});
			s.on('error', () => res(false));
		});
	for (let i = 0; ; i++) {
		if (await listening()) break;
		if (i > 50) throw new Error('php -S did not start');
		await new Promise((r) => setTimeout(r, 200));
	}
	if (bodyDir) mkdirSync(bodyDir, { recursive: true });
	let n = 0;

	// one curl per request; cookies travel as a header, set-cookie names are kept
	const fetchOnce = async ({ method = 'GET', uri, post = null, cookies = {} }) => {
		const args = ['-s', '-i', '-X', method, '-H', 'Host: localhost'];
		if (Object.keys(cookies).length)
			args.push(
				'-H',
				`Cookie: ${Object.entries(cookies)
					.map(([k, v]) => `${k}=${v}`)
					.join('; ')}`
			);
		// the body goes through stdin: a megabyte post does not fit in an argument
		if (post)
			args.push(
				'-H',
				'Content-Type: application/x-www-form-urlencoded',
				'--data-binary',
				'@-'
			);
		args.push(base + uri);
		const raw = spawnSync('curl', args, {
			maxBuffer: 512 << 20,
			input: post ? new URLSearchParams(post).toString() : undefined
		}).stdout;
		let sep = raw.indexOf('\r\n\r\n');
		let sepLen = 4;
		if (sep < 0) {
			sep = raw.indexOf('\n\n');
			sepLen = 2;
		}
		const lines = raw.subarray(0, sep).toString('latin1').split(/\r?\n/);
		const headers = {};
		const setCookies = [];
		for (const line of lines.slice(1)) {
			const i = line.indexOf(':');
			if (i < 0) continue;
			const k = line.slice(0, i).trim().toLowerCase();
			const v = line.slice(i + 1).trim();
			if (k === 'set-cookie') setCookies.push(v.split(';')[0]);
			else headers[k] = v;
		}
		const body = raw.subarray(sep + sepLen).toString('utf8');
		if (bodyDir) {
			n++;
			const name = `${String(n).padStart(2, '0')}-${method}-${uri.replace(/[^a-zA-Z0-9]+/g, '_')}.html`;
			writeFileSync(join(bodyDir, name), body);
		}
		return { status: Number(lines[0].split(' ')[1]), headers, setCookies, body };
	};

	const { lines } = await runFlow(fetchOnce, { users, size });
	const transcript = lines.join('\n') + '\n';
	writeFileSync(outPath, transcript);
	console.log(lines.join('\n'));
	console.log('transcript sha256', sha256(transcript));
} finally {
	server.kill('SIGTERM');
}
