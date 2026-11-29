interface Env {
	ARM: {
		idFromName(name: string): unknown;
		get(id: unknown): { fetch(request: Request): Promise<Response> };
	};
}

export class Arm {
	async fetch(): Promise<Response> {
		return Response.json({ arm: 'idle', pages: 0 });
	}
}

export default {
	async fetch(request: Request, env: Env): Promise<Response> {
		const name = new URL(request.url).searchParams.get('run') ?? 'a';
		return env.ARM.get(env.ARM.idFromName(name)).fetch(request);
	}
};
