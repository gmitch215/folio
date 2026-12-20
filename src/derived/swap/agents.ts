import { TranslationMiss } from './host.ts';
import type { Pager } from './pager.ts';

// header ints: the doorbell the agents ring, then the stop flag
const DOORBELL = 0;
const STOP = 1;
const HEADER = 4;
// one slot per agent: state, call, three arguments, result, error, error address
const SLOT = 8;
const [STATE, CALL, A, B, C, RESULT, ERROR, WHERE] = [0, 1, 2, 3, 4, 5, 6, 7];
const [IDLE, REQUEST, DONE] = [0, 1, 2];

// the compiler's library predates Atomics.waitAsync
const waitAsync = (
	Atomics as unknown as {
		waitAsync(
			array: Int32Array,
			index: number,
			value: number
		): { async: boolean; value: Promise<string> | string };
	}
).waitAsync;

const CALLS = ['slow', 'slow_w', 'stack_miss', 'range', 'copy', 'fill'] as const;
// the failures the service reports with their address, in the words of a `TranslationMiss`
const MISSES = ['page miss', 'address wrap', 'page straddle', 'stack window', 'bulk range'];

/** The shared words the owner of a pager and its agents talk through. Post it to each agent. */
export interface AgentChannel {
	buffer: SharedArrayBuffer;
	agents: number;
}

export function agentChannel(agents: number): AgentChannel {
	if (!Number.isInteger(agents) || agents < 1)
		throw new RangeError('folio.agents: at least one agent');
	return { buffer: new SharedArrayBuffer(4 * (HEADER + agents * SLOT)), agents };
}

export interface AgentService {
	/** requests answered so far */
	readonly served: number;
	/** ends the service after the request in hand */
	stop(): Promise<void>;
}

/**
 * Answers the page faults of every agent that runs a module over the pager's shared memory. The
 * pager is `pinned`, so a page mapped once keeps its frame, and this service is the only writer of the
 * page table. Run it on the thread that owns the pager and keep that thread free of wasm, so a request
 * never waits on an agent.
 */
export function serveAgents(pager: Pager, channel: AgentChannel): AgentService {
	if (!pager.pinned) throw new TypeError('folio.agents: the pager must be pinned');
	const ctl = new Int32Array(channel.buffer);
	const folio = pager.imports.folio as Record<string, (...args: number[]) => number | void>;
	const service = { served: 0, stop: async () => {} };
	const loop = (async () => {
		let seen = 0;
		for (;;) {
			const wait = waitAsync(ctl, DOORBELL, seen);
			if (wait.async) await wait.value;
			// read before the scan: a request rung after this point wakes the next wait at once
			seen = Atomics.load(ctl, DOORBELL);
			if (Atomics.load(ctl, STOP)) return;
			for (let agent = 0; agent < channel.agents; agent++) {
				const at = HEADER + agent * SLOT;
				if (Atomics.load(ctl, at + STATE) !== REQUEST) continue;
				ctl[at + ERROR] = 0;
				ctl[at + RESULT] = 0;
				try {
					const out = folio[CALLS[ctl[at + CALL]!]!]!(
						ctl[at + A]!,
						ctl[at + B]!,
						ctl[at + C]!
					);
					ctl[at + RESULT] = typeof out === 'number' ? out : 0;
				} catch (error) {
					const what = /^folio\.translate: (.*?) at 0x/.exec(
						(error as Error).message
					)?.[1];
					const known = what === undefined ? -1 : MISSES.indexOf(what);
					// a failure with no word in the list is reported as the last one, a service error
					ctl[at + ERROR] = known >= 0 ? known + 1 : MISSES.length + 1;
					const miss = error instanceof TranslationMiss ? error : undefined;
					ctl[at + WHERE] = miss?.address ?? 0;
					ctl[at + C] = miss?.bytes ?? 0;
				}
				Atomics.store(ctl, at + STATE, DONE);
				Atomics.notify(ctl, at + STATE);
				service.served++;
			}
		}
	})();
	service.stop = async () => {
		Atomics.store(ctl, STOP, 1);
		Atomics.add(ctl, DOORBELL, 1);
		Atomics.notify(ctl, DOORBELL);
		await loop;
	};
	return service;
}

/**
 * The `folio` imports of a translated module that runs on an agent thread. Each call that needs the
 * pager is sent to `serveAgents` and the thread waits for the answer, so call it from a worker.
 */
export function agentImports(channel: AgentChannel, agent: number) {
	if (!Number.isInteger(agent) || agent < 0 || agent >= channel.agents)
		throw new RangeError('folio.agents: no such agent');
	const ctl = new Int32Array(channel.buffer);
	const at = HEADER + agent * SLOT;
	const call = (kind: number, a: number, b: number, c: number): number => {
		ctl[at + CALL] = kind;
		ctl[at + A] = a;
		ctl[at + B] = b;
		ctl[at + C] = c;
		Atomics.store(ctl, at + STATE, REQUEST);
		Atomics.add(ctl, DOORBELL, 1);
		Atomics.notify(ctl, DOORBELL);
		while (Atomics.load(ctl, at + STATE) === REQUEST) Atomics.wait(ctl, at + STATE, REQUEST);
		const error = ctl[at + ERROR]!;
		const result = ctl[at + RESULT]!;
		const where = ctl[at + WHERE]! >>> 0;
		const bytes = ctl[at + C]! >>> 0;
		Atomics.store(ctl, at + STATE, IDLE);
		if (error)
			throw new TranslationMiss(where, bytes, MISSES[error - 1] ?? 'fault service error');
		return result;
	};
	return {
		folio: {
			slow: (pointer: number, offset: number, bytes: number) =>
				call(0, pointer, offset, bytes),
			slow_w: (pointer: number, offset: number, bytes: number) =>
				call(1, pointer, offset, bytes),
			stack_miss: (pointer: number) => void call(2, pointer, 0, 0),
			range: (address: number, bytes: number) => void call(3, address, bytes, 0),
			copy: (target: number, start: number, bytes: number) =>
				void call(4, target, start, bytes),
			fill: (address: number, value: number, bytes: number) =>
				void call(5, address, value, bytes)
		}
	};
}
