import { createPageCodec, sqlDerivedCheckpointStore } from '../../../src/derived.ts';
import {
	loadCheckpoint,
	saveCheckpoint,
	sqlCheckpointStore,
	type DurableObjectStorage
} from '../../../src/memory/continuation.ts';
import { initialImage, mutate, pages } from './program.ts';

interface Env {
	STORE: {
		idFromName(name: string): unknown;
		get(id: unknown): { fetch(request: Request): Promise<Response> };
	};
}

interface Ctx {
	storage: DurableObjectStorage;
	abort(reason?: string): void;
}

// Workers allow compiling Wasm at module scope, not inside a request
const codec = createPageCodec();
const module = initialImage();

const hex = (buffer: ArrayBuffer) =>
	Array.from(new Uint8Array(buffer), (b) => b.toString(16).padStart(2, '0')).join('');

export class Store {
	readonly instance = crypto.randomUUID();
	private readonly ctx: Ctx;
	private memory?: WebAssembly.Memory;
	private restored = false;

	constructor(ctx: Ctx) {
		this.ctx = ctx;
	}

	async fetch(request: Request): Promise<Response> {
		const url = new URL(request.url);
		const sql = this.ctx.storage.sql;
		const derived = sqlDerivedCheckpointStore(sql, { codec, module, maxChain: 3 });
		const plain = sqlCheckpointStore(sql, { prefix: 'plain_' });
		if (url.pathname === '/abort') {
			await this.ctx.storage.sync();
			this.ctx.abort('forced');
			return new Response('aborted');
		}
		if (url.pathname !== '/step') return new Response('not found', { status: 404 });
		const epoch = Number(url.searchParams.get('epoch'));
		if (!this.memory) {
			this.memory = new WebAssembly.Memory({ initial: pages, maximum: 64 });
			if (derived.latest()) {
				loadCheckpoint(derived, this.memory);
				this.restored = true;
			} else new Uint8Array(this.memory.buffer).set(module);
		}
		mutate(new Uint8Array(this.memory.buffer), epoch);
		saveCheckpoint(derived, this.memory);
		saveCheckpoint(plain, this.memory);
		const total = (query: string) => Number(sql.exec(query).toArray()[0]?.n ?? 0);
		return Response.json({
			epoch,
			instance: this.instance,
			restored: this.restored,
			sha: hex(await crypto.subtle.digest('SHA-256', this.memory.buffer)),
			derivedBytes: total('SELECT COALESCE(SUM(LENGTH(bytes)), 0) AS n FROM derived_rows'),
			derivedRows: total('SELECT COUNT(*) AS n FROM derived_rows'),
			plainBytes: total('SELECT COALESCE(SUM(LENGTH(bytes)), 0) AS n FROM plain_groups'),
			stats: derived.stats()
		});
	}
}

export default {
	async fetch(request: Request, env: Env): Promise<Response> {
		const run = new URL(request.url).searchParams.get('run') ?? 'a';
		return env.STORE.get(env.STORE.idFromName(run)).fetch(request);
	}
};
