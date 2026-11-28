// drupflare web-SAPI driver for the production php8.3 worker glue.
// one PHP instance per run, one sqlite file behind the worker's bridge. Each request is one pib_run
// of serve.php, which calls the Drupal kernel and leaves the response in /resp.body and /resp.meta.
import { readdirSync, readFileSync } from 'node:fs';
import { join } from 'node:path';
import { DatabaseSync } from 'node:sqlite';
import { pathToFileURL } from 'node:url';

const SERVE = readFileSync(new URL('./serve.php', import.meta.url), 'utf8');
const SETTINGS_OVERRIDE = readFileSync(new URL('./settings-override.php', import.meta.url), 'utf8');
// the production glue reads browser-style globals while it sets up its worker environment
globalThis.window ??= globalThis;
globalThis.document ??= {
	addEventListener() {},
	removeEventListener() {},
	body: { style: {}, appendChild() {} },
	currentScript: null,
	createElement() {
		return {};
	},
	fullscreenEnabled: false
};
globalThis.screen ??= {};
globalThis.location ??= { href: 'file:///' };
globalThis.self ??= globalThis;

const SET_PASSWORDS = readFileSync(new URL('./set-passwords.php', import.meta.url), 'utf8');
const SHIM = ['stub.php', 'PHP_CODEC.php', 'MB_FIX.php', 'ICONV_FIX.php', 'STANDIN_FIX.php'];

// the glue exposes no NODEFS, so the tree is copied into the instance's memory filesystem
function loadTree(php, hostDir, guestDir) {
	php.FS.mkdir(guestDir);
	for (const ent of readdirSync(hostDir, { withFileTypes: true })) {
		const h = join(hostDir, ent.name);
		const g = `${guestDir}/${ent.name}`;
		if (ent.isDirectory()) loadTree(php, h, g);
		else if (ent.isFile() && ent.name !== '.sqlite') php.FS.writeFile(g, readFileSync(h));
	}
}

// dataRoot holds web/runtime (the glue and its wasm), web/shim and web/bridge-lib.mjs
export async function openPhp({ dataRoot, drupalRoot, dbPath, memoryLimit = '512M' }) {
	const web = join(dataRoot, 'web');
	const bridge = await import(pathToFileURL(join(web, 'bridge-lib.mjs')).href);
	const PHP = (await import(pathToFileURL(join(web, 'runtime', 'php8.3-worker.mjs')).href))
		.default;
	const out = [];
	const php = await PHP({
		print: (s) => out.push(s),
		printErr: (s) => out.push(`E:${s}`),
		noInitialRun: true,
		wasmBinary: readFileSync(join(web, 'runtime', 'php8.3-worker.mjs.wasm'))
	});
	const db = new DatabaseSync(dbPath);
	installBridge(php, db, bridge);
	php.FS.writeFile(
		'/php.ini',
		`memory_limit=${memoryLimit}\ndisplay_errors=1\nerror_reporting=E_ALL\n`
	);
	loadTree(php, drupalRoot, '/drupal');
	const settings = '/drupal/sites/default/settings.php';
	php.FS.writeFile(settings, php.FS.readFile(settings, { encoding: 'utf8' }) + SETTINGS_OVERRIDE);
	php.FS.mkdir('/shim');
	for (const f of SHIM) php.FS.writeFile(`/shim/${f}`, readFileSync(join(web, 'shim', f)));
	php.FS.writeFile('/serve.php', SERVE);
	php.FS.writeFile('/set-passwords.php', SET_PASSWORDS);
	await php.ccall('pib_init', 'number', ['string'], ['embed'], { async: true });
	// EXTENSIONS_FIX is not run: it declares extension_loaded(), which this build already has
	for (const f of SHIM.slice(1)) {
		await phpRun(php, readFileSync(join(web, 'shim', f), 'utf8'));
	}
	return { php, out, db, bridge };
}

// runs a php file that begins with an open tag; pib_run takes the code with the tag blanked out
export function phpRun(php, source) {
	return php.ccall('pib_run', 'number', ['string'], [`     ${source.slice(5)}`], { async: true });
}

// one HTTP request as one pib_run; returns { status, headers: ['Name: value'], body: Buffer, errors }
export async function request(
	h,
	{ method = 'GET', uri = '/', get = {}, post = null, cookies = {} }
) {
	const cookie = Object.entries(cookies)
		.map(([k, v]) => `${k}=${v}`)
		.join('; ');
	h.php.FS.writeFile('/req.json', JSON.stringify({ method, uri, get, post, cookies, cookie }));
	h.php.FS.writeFile('/resp.meta', '{}');
	h.php.FS.writeFile('/resp.body', '');
	const from = h.out.length;
	const rc = await phpRun(h.php, '<?php require "/serve.php";');
	const meta = JSON.parse(new TextDecoder().decode(h.php.FS.readFile('/resp.meta')));
	const body = Buffer.from(h.php.FS.readFile('/resp.body'));
	const lines = h.out.slice(from);
	// a boot or request that throws leaves no meta; fail here rather than hand an empty body to the flow
	if (meta.status == null) {
		throw new Error(`php wrote no response (rc ${rc}): ${lines.join(' | ').slice(0, 800)}`);
	}
	return {
		rc,
		status: meta.status ?? null,
		headers: meta.headers ?? [],
		body,
		errors: lines.filter((l) => l.startsWith('E:'))
	};
}

// sets the passwords of the staged users; the caller generates them and keeps them in memory only
export function setPasswords(h, users) {
	h.php.FS.writeFile('/pw.json', JSON.stringify({ root: '/drupal', users }));
	return phpRun(h.php, '<?php require "/set-passwords.php";');
}

function execSql(db, bridge, sql, params) {
	const { text, values } = bridge.toPositional(sql, params);
	const stmt = db.prepare(text);
	const vals = values.map(bridge.bindable);
	if (stmt.columns().length > 0) {
		const rows = stmt.all(...vals);
		return { rows, rowsRead: rows.length, rowsWritten: 0, lastInsertRowid: 0, changes: 0 };
	}
	const r = stmt.run(...vals);
	return {
		rows: [],
		rowsRead: 0,
		rowsWritten: Number(r.changes),
		lastInsertRowid: Number(r.lastInsertRowid),
		changes: Number(r.changes)
	};
}

function execTxn(db, bridge, req) {
	const results = [];
	let readResult = null;
	db.exec('BEGIN IMMEDIATE');
	try {
		for (const st of req.statements ?? [])
			results.push(execSql(db, bridge, st.sql, st.params ?? []));
		if (req.read) readResult = execSql(db, bridge, req.read.sql, req.read.params ?? []);
		db.exec(req.commit === false ? 'ROLLBACK' : 'COMMIT');
		return { ok: true, results, readResult };
	} catch (e) {
		try {
			db.exec('ROLLBACK');
		} catch {
			/* no open transaction */
		}
		return { ok: false, error: String(e?.message ?? e) };
	}
}

function installBridge(php, db, bridge) {
	php.cfwSqlExec = (json) => {
		try {
			const { sql, params } = bridge.decode(JSON.parse(json));
			return JSON.stringify(
				bridge.encode({ ok: true, ...execSql(db, bridge, sql, params ?? []) })
			);
		} catch (e) {
			return JSON.stringify(bridge.encode({ ok: false, error: String(e?.message ?? e) }));
		}
	};
	php.cfwSqlTxn = (json) => {
		try {
			return JSON.stringify(
				bridge.encode(execTxn(db, bridge, bridge.decode(JSON.parse(json))))
			);
		} catch (e) {
			return JSON.stringify(bridge.encode({ ok: false, error: String(e?.message ?? e) }));
		}
	};
}

// the flow's send() over one instance: header lines become a lower-case map, set-cookie pairs a list
export function transport(h) {
	return async ({ method = 'GET', uri, post = null, cookies = {} }) => {
		const r = await request(h, { method, uri, post, cookies });
		const headers = {};
		const setCookies = [];
		for (const line of r.headers) {
			const i = line.indexOf(':');
			const k = line.slice(0, i).trim().toLowerCase();
			const v = line.slice(i + 1).trim();
			if (k === 'set-cookie') setCookies.push(v.split(';')[0]);
			else headers[k] = v;
		}
		return {
			status: r.status,
			headers,
			setCookies,
			body: r.body.toString('utf8'),
			errors: r.errors
		};
	};
}
