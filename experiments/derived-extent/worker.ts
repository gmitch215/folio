import { createPageDecoder } from '../../src/derived/codec.ts';
import { blockBytes, decodeDerived } from '../../src/derived/image.ts';
import extentBlocks from './assets/extent.blocks';
import fullBlocks from './assets/full.blocks';

interface Env {
	ARM: {
		idFromName(name: string): unknown;
		get(id: unknown): { fetch(request: Request): Promise<Response> };
	};
}

// Workers allow compiling Wasm at module scope and refuse it inside a request
const decoder = createPageDecoder();

const hex = (buffer: ArrayBuffer) =>
	Array.from(new Uint8Array(buffer), (b) => b.toString(16).padStart(2, '0')).join('');

function restore(packed: ArrayBuffer): WebAssembly.Memory {
	const view = new DataView(packed);
	const pages = view.getUint32(0, true);
	const memory = new WebAssembly.Memory({ initial: pages, maximum: pages });
	const out = new Uint8Array(memory.buffer);
	let at = 4 + pages * 4;
	for (let i = 0; i < pages; i++) {
		const length = view.getUint32(4 + i * 4, true);
		out.set(
			decodeDerived(decoder, new Uint8Array(packed, at, length), { index: i }),
			i * blockBytes
		);
		at += length;
	}
	return memory;
}

export class Arm {
	private memory?: WebAssembly.Memory;

	async fetch(request: Request): Promise<Response> {
		const arm = new URL(request.url).searchParams.get('arm') ?? 'idle';
		const t0 = performance.now();
		if (arm === 'full') this.memory = restore(fullBlocks);
		else if (arm === 'extent') this.memory = restore(extentBlocks);
		else if (arm !== 'idle') return new Response('unknown arm', { status: 400 });
		const sha = this.memory
			? hex(await crypto.subtle.digest('SHA-256', this.memory.buffer))
			: '';
		return Response.json({
			arm,
			pages: this.memory ? this.memory.buffer.byteLength / blockBytes : 0,
			sha256: sha,
			ms: Math.round(performance.now() - t0)
		});
	}
}

export default {
	async fetch(request: Request, env: Env): Promise<Response> {
		const name = new URL(request.url).searchParams.get('run') ?? 'a';
		return env.ARM.get(env.ARM.idFromName(name)).fetch(request);
	}
};
