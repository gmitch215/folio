/** One row of a fault curve: the counts a replay of the trace gives at one frame count. Shape of `faultCurve` (W2). */
export interface FaultCurveRow {
	frames: number;
	hard: number;
	soft: number;
	evictions: number;
	writebacks: number;
	thrash: number;
}

/** The part of a touch trace the planner reads. */
export interface PlanTrace {
	/** Distinct pages the trace touched. */
	distinct: number;
}

/**
 * Model costs for the planner, not measurements. `accessMultiplier` is the all-resident translated
 * run over native from the synthetic program in docs/studies/paged-interpreter-costs.md (1.21x inline,
 * 1.55x call). No per-fault cost has a source in the repo, so there is no default: pass
 * `faultSqliteSeconds` from your own measurement to get a fault time estimate.
 */
export interface SwapCosts {
	/** Seconds per hard fault served from the spill; unset means no fault time estimate. */
	faultSqliteSeconds?: number;
	/** Run time over native with every access checked. Carried for callers; `planSwap` does not read it. */
	accessMultiplier: { inline: number; call: number };
}

export const defaultSwapCosts: SwapCosts = {
	accessMultiplier: { inline: 1.21, call: 1.55 }
};

/** Bytes of one translation page; the pager's default page is 64 KiB. */
const pageBytes = 65536;
/** Bytes of one translation table: 65,536 entries of 4 bytes. */
const tableBytesDefault = 65536 * 4;
/** Evictions per distinct page above which a run is thrashing. */
const thrashLimit = 3;
/** Evictions per distinct page under which a frame count is suggested. */
const suggestTarget = 1.5;

export interface PlanOptions {
	trace: PlanTrace;
	/** The memory budget in bytes the plan must fit. */
	limitBytes: number;
	/** Bytes outside frames and tables. */
	fixedBytes: number;
	/** Frame counts to plan; each needs a row in `faultCurve`. */
	frames: number[];
	/** Translation table bytes counted as residency; default one 64 KiB-page table. */
	tableBytes?: number;
	/** Fault counts per frame count, from the trace replay. */
	faultCurve: FaultCurveRow[];
	costs?: Partial<SwapCosts>;
}

export interface PlanRow {
	frames: number;
	hard: number;
	soft: number;
	evictions: number;
	writebacks: number;
	/** Evictions per distinct page. */
	thrash: number;
	thrashing: boolean;
	/** Frame bytes at this frame count. */
	frameBytes: number;
	/** Frame plus table plus fixed bytes, in the same units as `limitBytes`. */
	residentBytes: number;
	fits: boolean;
	/** Hard faults times `costs.faultSqliteSeconds`; undefined when no cost was given. */
	estimatedFaultSeconds: number | undefined;
}

export interface SwapPlan {
	rows: PlanRow[];
	/**
	 * The smallest frame count whose thrash is under 1.5. Between two listed counts it is the
	 * linear interpolation, rounded up, so it is an estimate. Undefined when no listed count gets there.
	 */
	suggestedFrames: number | undefined;
}

/** Predicts faults, thrash and residency per frame count from a fault curve. */
export function planSwap(options: PlanOptions): SwapPlan {
	const costs: SwapCosts = {
		...defaultSwapCosts,
		...options.costs,
		accessMultiplier: {
			...defaultSwapCosts.accessMultiplier,
			...options.costs?.accessMultiplier
		}
	};
	const tableBytes = options.tableBytes ?? tableBytesDefault;
	const rows: PlanRow[] = options.frames.map((frames) => {
		const row = options.faultCurve.find((r) => r.frames === frames);
		if (!row) throw new RangeError(`faultCurve has no row for ${frames} frames`);
		const thrash = options.trace.distinct === 0 ? 0 : row.evictions / options.trace.distinct;
		const frameBytes = frames * pageBytes;
		const residentBytes = frameBytes + tableBytes + options.fixedBytes;
		return {
			frames,
			hard: row.hard,
			soft: row.soft,
			evictions: row.evictions,
			writebacks: row.writebacks,
			thrash,
			thrashing: thrash > thrashLimit,
			frameBytes,
			residentBytes,
			fits: residentBytes <= options.limitBytes,
			estimatedFaultSeconds:
				costs.faultSqliteSeconds === undefined
					? undefined
					: row.hard * costs.faultSqliteSeconds
		};
	});
	return { rows, suggestedFrames: suggest(rows) };
}

function suggest(rows: PlanRow[]): number | undefined {
	const sorted = [...rows].sort((a, b) => a.frames - b.frames);
	const at = sorted.findIndex((r) => r.thrash < suggestTarget);
	if (at < 0) return undefined;
	if (at === 0) return sorted[0]!.frames;
	const a = sorted[at - 1]!;
	const b = sorted[at]!;
	const f =
		a.frames + ((a.thrash - suggestTarget) / (a.thrash - b.thrash)) * (b.frames - a.frames);
	return Math.ceil(f);
}
