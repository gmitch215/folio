#!/usr/bin/env node
// static file server for test_fetch: serves files under ROOT and ignores Range, so a resumed
// download gets 200 with the whole file
import { createReadStream, statSync } from 'node:fs';
import { createServer } from 'node:http';
import { join, normalize } from 'node:path';

const port = Number(process.argv[2]);
const root = normalize(process.argv[3]);

createServer((req, res) => {
	let file: string;
	try {
		file = normalize(join(root, decodeURIComponent((req.url ?? '/').split('?')[0])));
	} catch {
		res.writeHead(400, { 'Content-Length': '0' });
		res.end();
		return;
	}
	let size = -1;
	try {
		const st = statSync(file);
		if (st.isFile() && file.startsWith(root)) size = st.size;
	} catch {
		size = -1;
	}
	if (size < 0) {
		res.writeHead(404, { 'Content-Length': '0' });
		res.end();
		return;
	}
	res.writeHead(200, {
		'Content-Length': String(size),
		'Content-Type': 'application/octet-stream'
	});
	if (req.method === 'HEAD') {
		res.end();
		return;
	}
	createReadStream(file).pipe(res);
}).listen(port, '127.0.0.1');
