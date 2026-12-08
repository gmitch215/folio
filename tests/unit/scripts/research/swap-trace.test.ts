import { expect, test } from 'vitest';
import { fidelityCell, summarize } from '../../../../scripts/research/swap-trace.ts';

test('the cell runner gives equal real and replayed stats at a small size', async () => {
	const row = await fidelityCell('random', 4, 300, false);
	expect(row.mismatched).toEqual([]);
	expect(row.real.evictions).toBeGreaterThan(0);
	expect(row.replay.evictions).toBe(row.real.evictions);
});

test('the rewrite cell replays more writebacks and the same number of fills', async () => {
	const row = await fidelityCell('sequential', 4, 300, true);
	expect(row.real.writebacks).toBe(0);
	expect(row.replay.writebacks).toBeGreaterThan(0);
	expect(row.mismatched).toEqual(['writebacks', 'cleanEvictions']);
	expect(row.replay.hard + row.replay.zero).toBe(row.real.hard + row.real.zero);
});

test('the rewrite cell is classed as an upper bound over a revisiting run', async () => {
	const row = await fidelityCell('sequential', 4, 2000, true);
	const summary = summarize({ cells: [row], curves: [], runs: [] });
	expect(summary.fidelity.rows[0]?.verdict).toBe('upper bound');
});

test('the summary takes the median and the ratio of the two slowdown arms', () => {
	const run = (arm: 'native' | 'traced', round: number, ms: number) => ({
		kind: 'run' as const,
		arm,
		round,
		steps: 10,
		ms,
		touches: arm === 'traced' ? 15 : null
	});
	const summary = summarize({
		cells: [],
		curves: [],
		runs: [
			run('native', 1, 4),
			run('traced', 1, 30),
			run('native', 2, 6),
			run('traced', 2, 10),
			run('native', 3, 8),
			run('traced', 3, 50),
			run('native', 4, 5),
			run('traced', 4, 20),
			run('native', 5, 7),
			run('traced', 5, 40)
		]
	});
	expect(summary.slowdown.native.medianMs).toBe(6);
	expect(summary.slowdown.traced.medianMs).toBe(30);
	expect(summary.slowdown.native.runsMs).toEqual([4, 6, 8, 5, 7]);
	expect(summary.slowdown.ratio).toBe(5);
});
