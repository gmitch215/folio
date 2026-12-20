import { DurableObject } from 'cloudflare:workers';

const PAGE = 65536;
const STEP_PAGES = 256;
const WIDE_MAX_PAGES = 98304;
const NARROW_MAX_PAGES = 65536;

const leb = (value) => {
	let n = BigInt(value);
	const out = [];
	do {
		let b = Number(n & 0x7fn);
		n >>= 7n;
		if (n) b |= 0x80;
		out.push(b);
	} while (n);
	return out;
};
const text = (s) => [s.length, ...new TextEncoder().encode(s)];
const section = (id, body) => [id, ...leb(body.length), ...body];
const body = (code) => [...leb(code.length), ...code];

// a module that owns one memory and exports grow, size and touch (one store per 4 KiB)
function memoryModule({ wide, shared, max }) {
	const t = wide ? 0x7e : 0x7f;
	const flags = (wide ? 4 : 0) | (shared ? 2 : 0) | 1;
	const add = wide ? 0x7c : 0x6a;
	const lt = wide ? 0x54 : 0x49;
	const konst = wide ? 0x42 : 0x41;
	const bytes = [
		0x00,
		0x61,
		0x73,
		0x6d,
		0x01,
		0x00,
		0x00,
		0x00,
		...section(1, [3, 0x60, 1, t, 1, t, 0x60, 0, 1, t, 0x60, 2, t, t, 0]),
		...section(3, [3, 0, 1, 2]),
		...section(5, [1, flags, ...leb(1), ...leb(max)]),
		...section(7, [
			4,
			...text('memory'),
			2,
			0,
			...text('grow'),
			0,
			0,
			...text('size'),
			0,
			1,
			...text('touch'),
			0,
			2
		]),
		...section(10, [
			3,
			...body([0, 0x20, 0, 0x40, 0, 0x0b]),
			...body([0, 0x3f, 0, 0x0b]),
			...body([
				0,
				0x03,
				0x40,
				0x20,
				0,
				0x41,
				1,
				0x3a,
				0,
				0,
				0x20,
				0,
				konst,
				0x80,
				0x20,
				add,
				0x22,
				0,
				0x20,
				1,
				lt,
				0x0d,
				0,
				0x0b,
				0x0b
			])
		])
	];
	return Uint8Array.from(bytes);
}

// compiled at module scope, because a request may not compile
const compiled = {};
for (const [name, options] of Object.entries({
	wide: { wide: true, shared: false, max: WIDE_MAX_PAGES },
	wideShared: { wide: true, shared: true, max: WIDE_MAX_PAGES },
	narrow: { wide: false, shared: false, max: NARROW_MAX_PAGES }
})) {
	try {
		compiled[name] = new WebAssembly.Module(memoryModule(options));
	} catch (error) {
		compiled[name] = `compile: ${error.message}`;
	}
}

const mib = (pages) => Number((BigInt(pages) * BigInt(PAGE)) / 1048576n);

export class Probe extends DurableObject {
	async fetch(request) {
		const url = new URL(request.url);
		const probe = url.searchParams.get('probe');
		const touch = url.searchParams.get('touch') === '1';
		const { readable, writable } = new TransformStream();
		const writer = writable.getWriter();
		const encoder = new TextEncoder();
		const say = async (record) => {
			const line = JSON.stringify({ probe, touch, ...record });
			console.log(line);
			await writer.write(encoder.encode(line + '\n'));
		};
		this.ctx.waitUntil(
			run(probe, touch, say).then(
				() => writer.close(),
				async (error) => {
					await say({ event: 'error', message: String(error?.message ?? error) });
					await writer.close();
				}
			)
		);
		return new Response(readable, { headers: { 'content-type': 'application/x-ndjson' } });
	}
}

async function run(probe, touch, say) {
	if (probe === 'c') return indexProbe(say);
	if (probe === 'd') return grow(say, jsMemory(), touch, false);
	const name = { a: 'wide', b: 'wideShared', e: 'narrow' }[probe];
	const module = compiled[name];
	if (typeof module === 'string')
		return say({ event: 'refused', stage: 'compile', message: module });
	let instance;
	try {
		instance = new WebAssembly.Instance(module, {});
	} catch (error) {
		return say({ event: 'refused', stage: 'instantiate', message: error.message });
	}
	return grow(say, instance.exports, touch, name !== 'narrow');
}

// the JS-created shared memory of the baseline, wrapped to look like the exports of a module
function jsMemory() {
	const memory = new WebAssembly.Memory({ initial: 1, maximum: NARROW_MAX_PAGES, shared: true });
	return {
		size: () => memory.buffer.byteLength / PAGE,
		grow: (pages) => {
			try {
				return memory.grow(pages);
			} catch {
				return -1;
			}
		},
		touch: (from, to) => {
			const view = new Uint8Array(memory.buffer);
			for (let at = from; at < to; at += 4096) view[at] = 1;
		}
	};
}

async function indexProbe(say) {
	for (const [label, descriptor] of [
		['number', { initial: 1, index: 'i64' }],
		['bigint', { initial: 1n, index: 'i64' }],
		['bigint-max', { initial: 1n, maximum: 98304n, index: 'i64' }]
	]) {
		try {
			const memory = new WebAssembly.Memory(descriptor);
			await say({ event: 'constructed', form: label, bytes: memory.buffer.byteLength });
		} catch (error) {
			await say({ event: 'refused', form: label, name: error.name, message: error.message });
		}
	}
}

async function grow(say, exports, touch, wide) {
	const limit = wide ? WIDE_MAX_PAGES : NARROW_MAX_PAGES;
	const big = (n) => (wide ? BigInt(n) : n);
	let pages = Number(exports.size());
	await say({ event: 'start', pages, mib: mib(pages), wide, limitMiB: mib(limit) });
	while (pages < limit) {
		const step = Math.min(STEP_PAGES, limit - pages);
		await say({ event: 'try', toMiB: mib(pages + step) });
		let before;
		try {
			before = Number(exports.grow(big(step)));
		} catch (error) {
			return say({
				event: 'refused',
				atMiB: mib(pages),
				name: error.name,
				message: error.message
			});
		}
		if (before === -1)
			return say({ event: 'refused', atMiB: mib(pages), message: 'grow returned -1' });
		const from = pages * PAGE;
		pages += step;
		if (touch) exports.touch(big(from), big(pages * PAGE));
		await say({ event: 'held', mib: mib(pages), touched: touch });
	}
	await say({ event: 'limit', mib: mib(pages) });
}

export default {
	fetch(request, env) {
		const url = new URL(request.url);
		const key = `${url.searchParams.get('probe')}-${url.searchParams.get('touch')}`;
		return env.PROBE.get(env.PROBE.idFromName(key)).fetch(request);
	}
};
