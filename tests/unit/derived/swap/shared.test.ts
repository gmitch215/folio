import binaryen from 'binaryen';
import { Worker } from 'node:worker_threads';
import { expect, test } from 'vitest';
import { TranslationMiss } from '../../../../src/derived/swap/host.ts';
import {
	agentChannel,
	LogicalHeap,
	Pager,
	serveAgents,
	translateModule
} from '../../../../src/derived/swap/index.ts';
import { HEAP, layout, mapStore, MEMORY_PAGES, PAGE, SPAN, TABLE } from './guest.ts';

const END = HEAP + SPAN;
// five state words, each on its own heap page
const COUNTER = HEAP + 0x10;
const LOCK = HEAP + PAGE + 0x20;
const DATA = HEAP + 2 * PAGE + 0x30;
const TURN = HEAP + 3 * PAGE + 0x40;
const PINGS = HEAP + 4 * PAGE + 0x50;
const FIVE_SECONDS = '5000000000';

function threadGuest(): Uint8Array {
	const wat = `(module
		(import "env" "memory" (memory ${MEMORY_PAGES} ${MEMORY_PAGES} shared))
		(global $sp (mut i32) (i32.const 0))
		(func $acquire (param $l i32)
			(block $got
				(loop $retry
					(br_if $got (i32.eqz (i32.atomic.rmw.cmpxchg (local.get $l) (i32.const 0) (i32.const 1))))
					(drop (memory.atomic.wait32 (local.get $l) (i32.const 1) (i64.const ${FIVE_SECONDS})))
					(br $retry))))
		(func $release (param $l i32)
			(i32.atomic.store (local.get $l) (i32.const 0))
			(drop (memory.atomic.notify (local.get $l) (i32.const 1))))
		(func (export "count") (param $n i32) (local $i i32)
			(loop $top
				(if (i32.lt_u (local.get $i) (local.get $n))
					(then
						(drop (i32.atomic.rmw.add (i32.const ${COUNTER}) (i32.const 1)))
						(local.set $i (i32.add (local.get $i) (i32.const 1)))
						(br $top)))))
		(func (export "locked") (param $n i32) (local $i i32)
			(loop $top
				(if (i32.lt_u (local.get $i) (local.get $n))
					(then
						(call $acquire (i32.const ${LOCK}))
						(i32.store (i32.const ${DATA}) (i32.add (i32.load (i32.const ${DATA})) (i32.const 1)))
						(call $release (i32.const ${LOCK}))
						(local.set $i (i32.add (local.get $i) (i32.const 1)))
						(br $top)))))
		(func (export "ping") (param $me i32) (param $rounds i32) (local $i i32)
			(loop $top
				(if (i32.lt_u (local.get $i) (local.get $rounds))
					(then
						(block $mine
							(loop $wait
								(br_if $mine (i32.eq (i32.atomic.load (i32.const ${TURN})) (local.get $me)))
								(drop (memory.atomic.wait32 (i32.const ${TURN}) (i32.sub (i32.const 1) (local.get $me)) (i64.const ${FIVE_SECONDS})))
								(br $wait)))
						(i32.store (i32.const ${PINGS}) (i32.add (i32.load (i32.const ${PINGS})) (i32.const 1)))
						(i32.atomic.store (i32.const ${TURN}) (i32.sub (i32.const 1) (local.get $me)))
						(drop (memory.atomic.notify (i32.const ${TURN}) (i32.const 1)))
						(local.set $i (i32.add (local.get $i) (i32.const 1)))
						(br $top)))))
		(func (export "read") (param i32) (result i32) (i32.atomic.load (local.get 0))))`;
	const mod = binaryen.parseText(wat);
	mod.setFeatures(
		binaryen.Features.MVP | binaryen.Features.Atomics | binaryen.Features.BulkMemory
	);
	const bytes = mod.emitBinary();
	mod.dispose();
	return bytes;
}

function setup(frames: number, agents: number) {
	const memory = new WebAssembly.Memory({
		initial: MEMORY_PAGES,
		maximum: MEMORY_PAGES,
		shared: true
	});
	const pager = new Pager({
		memory,
		layout: layout(frames),
		frames,
		store: mapStore(),
		logicalBytes: END
	});
	const channel = agentChannel(agents);
	return { memory, pager, channel, service: serveAgents(pager, channel) };
}

function runAgent(
	bytes: Uint8Array,
	s: ReturnType<typeof setup>,
	agent: number,
	calls: (string | number)[][]
): Promise<unknown[]> {
	return new Promise((resolve, reject) => {
		const worker = new Worker(new URL('./agent.mjs', import.meta.url), {
			workerData: { bytes, memory: s.memory, channel: s.channel, agent, calls }
		});
		worker.once('message', resolve);
		worker.once('error', reject);
	});
}

test('workers share one memory over a pinned pager: a counter, a lock and a wait/notify ping', async () => {
	const { bytes } = await translateModule(threadGuest(), { tableBase: TABLE });
	const s = setup(5, 3);
	expect(s.pager.pinned).toBe(true);
	const first = [HEAP, LOCK, DATA, TURN, PINGS].map((a) => (a - (a % PAGE)) / PAGE);
	const entries = () =>
		Array.from(new Int32Array(s.memory.buffer, TABLE, 65536).slice(first[0]!, first[0]! + 5));
	expect(entries().every((entry) => entry === -1)).toBe(true);

	const rounds = 400;
	await Promise.all([
		runAgent(bytes, s, 0, [
			['count', 40000],
			['locked', 15000],
			['ping', 0, rounds]
		]),
		runAgent(bytes, s, 1, [
			['count', 40000],
			['locked', 15000],
			['ping', 1, rounds]
		]),
		runAgent(bytes, s, 2, [
			['count', 40000],
			['locked', 15000]
		])
	]);
	await s.service.stop();

	const heap = new LogicalHeap(s.pager);
	const word = (a: number) => new DataView(heap.read(a, 4).buffer).getInt32(0, true);
	expect(word(COUNTER)).toBe(3 * 40000);
	expect(word(DATA)).toBe(3 * 15000);
	expect(word(PINGS)).toBe(2 * rounds);

	// each page was filled once and kept its frame: no copy of a page for a second agent to find
	const stats = s.pager.stats;
	expect(stats.evictions + stats.unmaps + stats.soft + stats.pairMoves).toBe(0);
	expect(stats.zero + stats.hard).toBe(5);
	expect(s.pager.residentFrames()).toBe(5);
	const mapped = entries();
	expect(mapped.every((entry) => entry !== -1)).toBe(true);
	expect(new Set(mapped.map((delta, k) => delta + (first[0]! + k) * PAGE)).size).toBe(5);
	// the fast path answers every hit; the service only sees misses
	expect(s.service.served).toBeGreaterThanOrEqual(5);
	expect(s.service.served).toBeLessThan(60);
});

test('an agent gets the typed miss for an address outside the memory', async () => {
	const { bytes } = await translateModule(threadGuest(), { tableBase: TABLE });
	const s = setup(5, 1);
	const [outcome] = await runAgent(bytes, s, 0, [['read', END + 64]]);
	await s.service.stop();
	expect(outcome).toMatch(/page miss at 0x/);
});

test('a pinned pager never moves a page: frames run out, and a straddle needs adjacent frames', () => {
	const entries = (memory: WebAssembly.Memory) =>
		Array.from(new Int32Array(memory.buffer, TABLE, 65536).slice(16, 24));

	const two = setup(2, 1);
	two.pager.slowWrite(HEAP, 0, 4);
	two.pager.slow(HEAP + 2 * PAGE, 0, 4);
	const held = entries(two.memory);
	expect(() => two.pager.slow(HEAP + 4 * PAGE, 0, 4)).toThrow(RangeError);
	// the mapped entries did not change, and the third page got none
	expect(entries(two.memory)).toEqual(held);
	expect(two.pager.stats.evictions).toBe(0);

	// pages 16 and 18 hold frames 16 and 17, so page 17 lands on frame 18: not next to page 16
	const three = setup(3, 1);
	three.pager.slow(HEAP, 0, 4);
	three.pager.slow(HEAP + 2 * PAGE, 0, 4);
	expect(() => three.pager.slow(HEAP + PAGE - 2, 0, 4)).toThrow(TranslationMiss);
	expect(three.pager.stats.pairMoves).toBe(0);
});

test('a pager over memory that is not shared evicts as before, and pinned is a choice', () => {
	const memory = new WebAssembly.Memory({ initial: MEMORY_PAGES, maximum: MEMORY_PAGES });
	const make = (pinned?: boolean) =>
		new Pager({
			memory,
			layout: layout(2),
			frames: 2,
			store: mapStore(),
			logicalBytes: END,
			pinned
		});
	expect(make().pinned).toBe(false);
	expect(make(true).pinned).toBe(true);
	expect(() => serveAgents(make(), agentChannel(1))).toThrow('pinned');
});
