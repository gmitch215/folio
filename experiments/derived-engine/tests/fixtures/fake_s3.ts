#!/usr/bin/env node
// just enough S3 for test_upload: single PUT, multipart create/part/complete/abort and HEAD. modes:
// ok, fail_once:N (part N answers 500 the first time), fail_times:N:K, bad_complete (complete answers
// 200 with <Error>); a part for an unknown upload id answers 404 NoSuchUpload
import { createHash } from 'node:crypto';
import { appendFileSync, writeFileSync } from 'node:fs';
import { createServer, type IncomingMessage, type ServerResponse } from 'node:http';
import { join } from 'node:path';

const port = Number(process.argv[2]);
const out = process.argv[3];
const mode = process.argv[4];

interface Obj {
	data: Buffer;
	etag: string;
	meta: Record<string, string>;
}

interface Upload {
	path: string;
	parts: Map<number, { data: Buffer; etag: string }>;
	meta: Record<string, string>;
}

const objects = new Map<string, Obj>();
const uploads = new Map<string, Upload>();
const failed = new Set<number>();
const fails = new Map<string | number, number>();

const md5 = (data: Buffer | string): string => createHash('md5').update(data).digest('hex');

function log(line: string): void {
	appendFileSync(join(out, 'requests.log'), line + '\n');
}

function splitUrl(url: string): { path: string; query: string } {
	const i = url.indexOf('?');
	return i < 0 ? { path: url, query: '' } : { path: url.slice(0, i), query: url.slice(i + 1) };
}

// like urllib's parse_qs: blank values are dropped
function parseQs(query: string): Map<string, string[]> {
	const q = new Map<string, string[]>();
	for (const part of query.split('&')) {
		const eq = part.indexOf('=');
		if (eq < 0) continue;
		const k = decodeURIComponent(part.slice(0, eq).replace(/\+/g, ' '));
		const v = decodeURIComponent(part.slice(eq + 1).replace(/\+/g, ' '));
		if (!v) continue;
		q.set(k, [...(q.get(k) ?? []), v]);
	}
	return q;
}

function meta(req: IncomingMessage): Record<string, string> {
	const m: Record<string, string> = {};
	for (const [k, v] of Object.entries(req.headers)) {
		if (k.startsWith('x-amz-meta-') && typeof v === 'string') m[k] = v;
	}
	return m;
}

function readBody(req: IncomingMessage): Promise<Buffer> {
	return new Promise((resolve, reject) => {
		const chunks: Buffer[] = [];
		req.on('data', (c: Buffer) => chunks.push(c));
		req.on('end', () => resolve(Buffer.concat(chunks)));
		req.on('error', reject);
	});
}

function reply(
	req: IncomingMessage,
	res: ServerResponse,
	code: number,
	body: Buffer | string = '',
	headers: [string, string][] = []
): void {
	const h: Record<string, string> = {};
	for (const [k, v] of headers) h[k] = v;
	h['Content-Length'] = String(Buffer.byteLength(body));
	res.writeHead(code, h);
	if (req.method !== 'HEAD') res.end(body);
	else res.end();
}

async function handle(req: IncomingMessage, res: ServerResponse): Promise<void> {
	const { path, query } = splitUrl(req.url ?? '/');
	const method = req.method ?? '';

	if (method === 'HEAD') {
		log('HEAD ' + path);
		const o = objects.get(path);
		if (!o) return reply(req, res, 404);
		res.writeHead(200, { 'Content-Length': String(o.data.length), ETag: `"${o.etag}"` });
		res.end();
		return;
	}

	if (method === 'GET') {
		log('GET ' + path);
		if (mode.startsWith('get_fail:') && (fails.get('get') ?? 0) < Number(mode.split(':')[1])) {
			fails.set('get', (fails.get('get') ?? 0) + 1);
			return reply(req, res, 500);
		}
		const o = objects.get(path);
		if (!o) return reply(req, res, 404);
		const [a, b] = (req.headers.range ?? 'bytes=0-').split('=')[1].split('-');
		const data = o.data.subarray(Number(a), b ? Number(b) + 1 : undefined);
		return reply(req, res, 206, data);
	}

	if (method === 'PUT') {
		const q = parseQs(query);
		const data = await readBody(req);
		log('PUT ' + path + (query ? '?' + query : ''));
		const want = req.headers['content-md5'];
		if (
			want !== undefined &&
			!Buffer.from(want, 'base64').equals(createHash('md5').update(data).digest())
		) {
			return reply(req, res, 400, '<Error><Code>BadDigest</Code></Error>');
		}
		if (q.has('partNumber')) {
			const n = Number(q.get('partNumber')?.[0]);
			if (mode === `fail_once:${n}` && !failed.has(n)) {
				failed.add(n);
				return reply(req, res, 500);
			}
			// fail_times:N:K: part N answers 500 the first K times (K=4 outlasts one attempt's retries)
			if (
				mode.startsWith(`fail_times:${n}:`) &&
				(fails.get(n) ?? 0) < Number(mode.split(':')[2])
			) {
				fails.set(n, (fails.get(n) ?? 0) + 1);
				return reply(req, res, 500);
			}
			const up = uploads.get(q.get('uploadId')?.[0] ?? '');
			if (!up) {
				return reply(req, res, 404, '<Error><Code>NoSuchUpload</Code></Error>');
			}
			const etag = md5(data);
			up.parts.set(n, { data, etag });
			return reply(req, res, 200, '', [['ETag', `"${etag}"`]]);
		}
		objects.set(path, { data, etag: md5(data), meta: meta(req) });
		return reply(req, res, 200);
	}

	if (method === 'POST') {
		const data = await readBody(req);
		log('POST ' + path + '?' + query);
		if (query === 'uploads' || query === 'uploads=') {
			// as long as an R2 upload id (343 bytes) and then some
			const uid = `u+${uploads.size + 1}/x` + 'a'.repeat(400);
			uploads.set(uid, { path, parts: new Map(), meta: meta(req) });
			const body = `<InitiateMultipartUploadResult><UploadId>${uid}</UploadId></InitiateMultipartUploadResult>`;
			return reply(req, res, 200, body);
		}
		const up = uploads.get(parseQs(query).get('uploadId')?.[0] ?? '');
		if (!up) {
			// an unknown upload id drops the connection without an answer
			res.socket?.destroy();
			return;
		}
		if (mode === 'bad_complete') {
			return reply(req, res, 200, '<Error><Code>InternalError</Code></Error>');
		}
		const names = [...up.parts.keys()].sort((x, y) => x - y);
		const whole = Buffer.concat(names.map((n) => up.parts.get(n)?.data ?? Buffer.alloc(0)));
		for (const n of names) {
			if (!data.toString('utf8').includes(`"${up.parts.get(n)?.etag}"`)) {
				return reply(req, res, 400, '<Error><Code>InvalidPart</Code></Error>');
			}
		}
		const etag = createHash('md5')
			.update(
				Buffer.concat(names.map((n) => Buffer.from(up.parts.get(n)?.etag ?? '', 'hex')))
			)
			.digest('hex');
		objects.set(up.path, { data: whole, etag: `${etag}-${names.length}`, meta: up.meta });
		writeFileSync(join(out, 'object.bin'), whole);
		const keys = Object.keys(up.meta).sort();
		writeFileSync(join(out, 'meta.txt'), keys.map((k) => `${k}=${up.meta[k]}\n`).join(''));
		return reply(
			req,
			res,
			200,
			'<CompleteMultipartUploadResult><ETag>x</ETag></CompleteMultipartUploadResult>'
		);
	}

	if (method === 'DELETE') {
		log('DELETE ' + path + '?' + query);
		uploads.delete(parseQs(query).get('uploadId')?.[0] ?? '');
		return reply(req, res, 204);
	}

	return reply(req, res, 501);
}

const server = createServer((req, res) => {
	handle(req, res).catch(() => res.socket?.destroy());
});
server.listen(port, '127.0.0.1', () => {
	writeFileSync(join(out, 'ready'), '');
});
