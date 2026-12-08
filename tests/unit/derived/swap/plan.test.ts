import { expect, test } from 'vitest';
import { planSwap, type FaultCurveRow } from '../../../../src/derived/swap/plan.ts';

const PAGE = 65536;
const trace = { distinct: 100 };
// evictions per distinct page: 5 (thrashing), 3 (at the limit, not over it), 1.2 (under 1.5)
const curve: FaultCurveRow[] = [
	{ frames: 4, hard: 900, soft: 10, evictions: 500, writebacks: 400, thrash: 5 },
	{ frames: 8, hard: 300, soft: 10, evictions: 300, writebacks: 200, thrash: 3 },
	{ frames: 16, hard: 120, soft: 10, evictions: 120, writebacks: 60, thrash: 1.2 }
];

test('each frame count gets its fault counts and a thrash rate per distinct page', () => {
	const plan = planSwap({
		trace,
		limitBytes: 1 << 30,
		fixedBytes: 0,
		frames: [4, 8, 16],
		faultCurve: curve
	});
	expect(plan.rows.map((r) => [r.frames, r.hard, r.evictions, r.thrash])).toEqual([
		[4, 900, 500, 5],
		[8, 300, 300, 3],
		[16, 120, 120, 1.2]
	]);
});

test('thrashing is flagged above 3 evictions per distinct page, not at 3', () => {
	const plan = planSwap({
		trace,
		limitBytes: 1 << 30,
		fixedBytes: 0,
		frames: [4, 8, 16],
		faultCurve: curve
	});
	expect(plan.rows.map((r) => r.thrashing)).toEqual([true, false, false]);
});

test('suggestedFrames interpolates between the last failing and the first passing count, rounded up', () => {
	// between 8 (thrash 3) and 16 (thrash 1.2): 8 + (3 - 1.5) / (3 - 1.2) * 8 = 14.67, so 15
	const plan = planSwap({
		trace,
		limitBytes: 1 << 30,
		fixedBytes: 0,
		frames: [4, 8, 16],
		faultCurve: curve
	});
	expect(plan.suggestedFrames).toBe(15);
});

test('suggestedFrames is the first listed count when that count already passes', () => {
	const passing = [{ frames: 4, hard: 1, soft: 0, evictions: 50, writebacks: 0, thrash: 0.5 }];
	const plan = planSwap({
		trace,
		limitBytes: 1 << 30,
		fixedBytes: 0,
		frames: [4],
		faultCurve: passing
	});
	expect(plan.suggestedFrames).toBe(4);
});

test('suggestedFrames is undefined when no listed count gets under 1.5', () => {
	const plan = planSwap({
		trace,
		limitBytes: 1 << 30,
		fixedBytes: 0,
		frames: [4, 8],
		faultCurve: curve.slice(0, 2)
	});
	expect(plan.suggestedFrames).toBeUndefined();
});

test('fits flips exactly at the limit: frames, the default table and fixed bytes', () => {
	// 4 frames of 64 KiB, one 256 KiB table, no fixed bytes: 524,288 bytes
	const at = planSwap({
		trace,
		limitBytes: 4 * PAGE + 4 * PAGE,
		fixedBytes: 0,
		frames: [4],
		faultCurve: curve
	});
	const under = planSwap({
		trace,
		limitBytes: 4 * PAGE + 4 * PAGE - 1,
		fixedBytes: 0,
		frames: [4],
		faultCurve: curve
	});
	expect(at.rows[0]!.residentBytes).toBe(8 * PAGE);
	expect(at.rows[0]!.fits).toBe(true);
	expect(under.rows[0]!.fits).toBe(false);
});

test('estimatedFaultSeconds is unset without a cost and hard faults times the cost with one', () => {
	const bare = planSwap({
		trace,
		limitBytes: 1 << 30,
		fixedBytes: 0,
		frames: [4],
		faultCurve: curve
	});
	expect(bare.rows[0]!.estimatedFaultSeconds).toBeUndefined();
	const plan = planSwap({
		trace,
		limitBytes: 1 << 30,
		fixedBytes: 0,
		frames: [4],
		faultCurve: curve,
		costs: { faultSqliteSeconds: 1e-3 }
	});
	expect(plan.rows[0]!.estimatedFaultSeconds).toBeCloseTo(0.9, 12);
});

test('a frame count with no row in the fault curve is refused', () => {
	expect(() =>
		planSwap({ trace, limitBytes: 1 << 30, fixedBytes: 0, frames: [32], faultCurve: curve })
	).toThrow(RangeError);
});
