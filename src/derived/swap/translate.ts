import type binaryenTyped from 'binaryen';
import { analyzeElision, type ElideSite } from './elide.ts';
import { MISS_ENTRY } from './host.ts';
import { binaryen, children, loadBinaryen, memoryOps, type Setter } from './walk.ts';

export * from './host.ts';

const LAST_BYTE_OF_PAGE = 0x10000;
// the last page of a 4 GiB space, which a 32-bit memory cannot hold
const CACHE_EMPTY = -LAST_BYTE_OF_PAGE;
const SETTLE_ROUNDS = 8;
// byte count of the wrapped slow call that traps a hoisted loop whose keys never stay resident together
export const SETTLE_BOUND_BYTES = 7770001;

export interface TranslateOptions {
	/** log2 of the translation page, default 16 (64 KiB); 12 gives 4 KiB pages and finer paging */
	pageShift?: number;
	/** address bits the page table covers, default 32 - pageShift (the whole 4 GiB space); fewer bits fold higher addresses onto the table */
	tableBits?: number;
	/** `call` sends every checked access through one shared helper, `inline` expands the lookup */
	shape?: 'call' | 'inline' | 'hybrid';
	/** hybrid: names of the functions that take the inline shape behind an identity compare; the rest take the call shape */
	hot?: ReadonlySet<string>;
	/** hybrid: byte address below which every page is identity-mapped, so a hot access under it skips the table */
	idtop?: number;
	/** active data segments become passive, applied by an exported `folio_init_data` */
	passiveData?: boolean;
	/** leave stack-derived and static-address accesses untranslated */
	exempt?: boolean;
	/** lift lookups of loop-invariant bases out of call-free innermost loops */
	hoist?: boolean;
	/** skip the page-crossing check where the align immediate is at least the access width */
	trustAlign?: boolean;
	/** add a counter per access class, exported as `__folio_n_<class>`, and `__folio_n_miss` */
	count?: boolean;
	/** keep the last page base and delta per function (locals) or per site (globals) */
	cache?: 'function' | 'site';
	/** ranges the host keeps resident and identity-mapped; an access wholly inside one skips the table */
	arenas?: { lo: number; size: number }[];
	/** census arm: count each checked access in its own i32 slot at `base` and leave it untranslated */
	census?: { base: number; sites: CensusSite[] };
	/** one lookup per run of accesses off one pointer when nothing between them can run the pager */
	groups?: boolean;
	/** cost floor: no access is checked, so only the rest of the pass (stack bound, module size) remains */
	floor?: boolean;
	/** address of the 65,536-entry i32 table inside linear memory */
	tableBase: number;
	/** stores look up a second table that holds only pages already marked dirty; a miss calls `folio.slow_w`. Both shapes take it; the call shape adds a `folio_xl_w` helper beside `folio_xl` */
	dirty?: boolean;
	/** address of the write table when `dirty` is set */
	writeTableBase?: number;
	/** constant addresses below this stay untranslated when `exempt` is set */
	staticLimit?: number;
	/** lowest stack pointer value the pinned stack window allows when `exempt` is set */
	stackFloor?: number;
	/** every translated access calls `folio.touch(ea, width, write)` instead of the table; call shape only */
	trace?: boolean;
}

export type CensusSite = Omit<ElideSite, 'expr'> & { id: number; fn: number };

export interface TranslateStats {
	loads: number;
	stores: number;
	sites: Record<'stack' | 'static' | 'hoisted' | 'checked', number>;
	prologueChecks: number;
	hoistedLoops: number;
	hoistedKeys: number;
	cacheSites: number;
	arenaSites: number;
	groupSites: number;
	/** hybrid: checked accesses in hot functions, each behind an identity compare */
	inlineSites: number;
	/** hybrid: checked accesses in cold functions, which call the shared helper */
	callSites: number;
	/** hybrid: constant addresses wholly under `idtop`, left untranslated */
	idtopSites: number;
	bytesIn: number;
	bytesOut: number;
}

export class TranslateRefusal extends Error {
	reasons: string[];
	constructor(reasons: string[]) {
		super(`folio.translate refuses this module: ${reasons.join('; ')}`);
		this.name = 'TranslateRefusal';
		this.reasons = reasons;
	}
}

export interface TranslatedModule {
	bytes: Uint8Array;
	stats: TranslateStats;
	/** the host imports the module declares, as `module.name` */
	imports: string[];
}

type Class = 'stack' | 'static' | 'hoisted' | 'checked';

interface Key {
	base: number;
	add: number;
	offset: number;
	bytes: number;
	straddle: boolean;
	local: number;
}

/**
 * Rewrites every load and store of a module with an imported memory so the address goes through a
 * 64 KiB page table that lives in that memory at `tableBase`: one i32 per page holding the frame's
 * delta (frame base minus page base, a multiple of 64 KiB) or -1 for a page that is not resident.
 * The access keeps its own align and offset immediates and is applied to `ptr + delta`.
 */
export function translate(input: Uint8Array, options: TranslateOptions): TranslatedModule {
	const shape = options.shape ?? 'inline';
	if (options.trace && options.dirty)
		throw new TranslateRefusal([
			'trace and dirty are exclusive; the touch call already carries the write bit'
		]);
	if (options.trace && shape !== 'call') throw new TranslateRefusal(['trace needs shape call']);
	const tableBase = options.tableBase;
	const stats: TranslateStats = {
		loads: 0,
		stores: 0,
		sites: { stack: 0, static: 0, hoisted: 0, checked: 0 },
		prologueChecks: 0,
		hoistedLoops: 0,
		hoistedKeys: 0,
		cacheSites: 0,
		arenaSites: 0,
		groupSites: 0,
		inlineSites: 0,
		callSites: 0,
		idtopSites: 0,
		bytesIn: input.length,
		bytesOut: 0
	};
	const mod = binaryen.readBinary(input);
	// Features.All also turns on compact imports, which V8 rejects
	mod.setFeatures(
		binaryen.Features.MVP |
			binaryen.Features.MutableGlobals |
			binaryen.Features.SignExt |
			binaryen.Features.NontrappingFPToInt |
			binaryen.Features.BulkMemory |
			binaryen.Features.Atomics |
			binaryen.Features.SIMD128 |
			binaryen.Features.Multivalue |
			binaryen.Features.ReferenceTypes
	);
	try {
		return run(mod, options, shape, tableBase, stats);
	} finally {
		mod.dispose();
	}
}

function run(
	mod: binaryenTyped.Module,
	options: TranslateOptions,
	shape: 'call' | 'inline' | 'hybrid',
	tableBase: number,
	stats: TranslateStats
): TranslatedModule {
	const i32 = binaryen.i32;
	const hybrid = shape === 'hybrid';
	const idtop = options.idtop ?? 0;
	if (hybrid) {
		if (!options.hot || options.idtop === undefined)
			throw new TypeError('folio.translate: hybrid needs hot and idtop');
		if (!Number.isInteger(idtop) || idtop < 0 || idtop > 0xffffffff)
			throw new TypeError('folio.translate: idtop must be an integer in [0, 2^32)');
		if (
			options.hoist ||
			options.cache ||
			options.arenas ||
			options.groups ||
			options.census ||
			options.floor
		)
			throw new TypeError(
				'folio.translate: hybrid needs no hoist, cache, arenas, groups, census or floor'
			);
		const names = new Set<string>();
		for (let k = 0; k < mod.getNumFunctions(); k++)
			names.add(binaryen.Function.getName(mod.getFunctionByIndex(k)));
		const missing = [...options.hot].filter((name) => !names.has(name));
		if (missing.length)
			throw new TranslateRefusal(
				missing.map((name) => `hot function not in module: ${name}`)
			);
	} else if (options.hot || options.idtop !== undefined)
		throw new TypeError('folio.translate: hot and idtop need shape hybrid');
	// the page size is a choice; these shadow the 64 KiB module constants
	const pageShift = options.pageShift ?? 16;
	const LAST_BYTE_OF_PAGE = 1 << pageShift;
	const CACHE_EMPTY = -LAST_BYTE_OF_PAGE;
	const pageMask = LAST_BYTE_OF_PAGE - 1;
	const tableBits = options.tableBits ?? 32 - pageShift;
	const unknown = new Set<string>();
	if (options.groups && (shape === 'call' || options.cache || options.arenas || options.census))
		throw new TypeError(
			'folio.translate: groups needs the inline shape and no cache, arenas or census'
		);
	if (options.dirty) {
		if (options.writeTableBase === undefined)
			throw new TypeError('folio.translate: dirty needs writeTableBase');
		if (
			options.hoist ||
			options.cache ||
			options.arenas ||
			options.groups ||
			options.census ||
			options.floor
		)
			throw new TypeError(
				'folio.translate: dirty needs no hoist, cache, arenas, groups, census or floor'
			);
	}
	// the stack pointer matters only to the exempt window; a module without a stack still translates
	const exempt = !!options.exempt;
	if (exempt && mod.getNumGlobals() === 0)
		throw new TranslateRefusal(['no stack pointer global']);
	const spName = mod.getNumGlobals()
		? binaryen.getGlobalInfo(mod.getGlobalByIndex(0)).name
		: undefined;
	const staticLimit = options.staticLimit ?? 0;
	const stackFloor = options.stackFloor ?? 0;
	const arenas = options.arenas ?? [];
	let siteCount = 0;
	const imports = {
		slow: 'folio_slow',
		slowWrite: 'folio_slow_w',
		stackMiss: 'folio_stack_miss'
	};
	if (options.trace)
		mod.addFunctionImport(
			'folio_touch',
			'folio',
			'touch',
			binaryen.createType([i32, i32, i32]),
			i32
		);
	else
		mod.addFunctionImport(
			imports.slow,
			'folio',
			'slow',
			binaryen.createType([i32, i32, i32]),
			i32
		);
	if (options.dirty)
		mod.addFunctionImport(
			imports.slowWrite,
			'folio',
			'slow_w',
			binaryen.createType([i32, i32, i32]),
			i32
		);
	mod.addFunctionImport(
		imports.stackMiss,
		'folio',
		'stack_miss',
		binaryen.createType([i32]),
		binaryen.none
	);
	const counters: Record<string, string> = {};
	if (options.count)
		for (const cls of ['stack', 'static', 'hoisted', 'checked', 'miss', 'member']) {
			counters[cls] = `__folio_n_${cls}`;
			mod.addGlobal(counters[cls]!, i32, true, mod.i32.const(0));
			mod.addGlobalExport(counters[cls]!, counters[cls]!);
		}

	const tableLoad = (a: () => number, write = false) =>
		mod.i32.load(
			write ? options.writeTableBase! : tableBase,
			4,
			mod.i32.and(
				mod.i32.shr_u(a(), mod.i32.const(pageShift - 2)),
				mod.i32.const(((1 << tableBits) - 1) << 2)
			)
		);
	const slowCall = (p: () => number, o: number, bytes: number, write = false) =>
		mod.call(
			write ? imports.slowWrite : imports.slow,
			[p(), mod.i32.const(o), mod.i32.const(bytes)],
			i32
		);

	if (shape !== 'inline') {
		// (p, o, n) -> p + delta, the lookup of the inline form with o and n as arguments
		const get = (k: number) => mod.local.get(k, i32);
		const helper = (name: string, write: boolean) => {
			if (options.trace) {
				const touch = mod.call(
					'folio_touch',
					[mod.i32.add(get(0), get(1)), get(2), mod.i32.const(write ? 1 : 0)],
					i32
				);
				mod.addFunction(
					name,
					binaryen.createType([i32, i32, i32]),
					i32,
					[],
					mod.i32.add(get(0), touch)
				);
				return;
			}
			const body = mod.block(
				null,
				[
					mod.local.set(3, mod.i32.add(get(0), get(1))),
					mod.local.set(
						4,
						tableLoad(() => get(3), write)
					),
					mod.if(
						mod.i32.or(
							mod.i32.or(
								mod.i32.eq(get(4), mod.i32.const(MISS_ENTRY)),
								mod.i32.lt_u(get(3), get(0))
							),
							mod.i32.gt_u(
								mod.i32.and(get(3), mod.i32.const(pageMask)),
								mod.i32.sub(mod.i32.const(LAST_BYTE_OF_PAGE), get(2))
							)
						),
						mod.local.set(
							4,
							mod.call(
								write ? imports.slowWrite : imports.slow,
								[get(0), get(1), get(2)],
								i32
							)
						)
					),
					mod.i32.add(get(0), get(4))
				],
				i32
			);
			mod.addFunction(name, binaryen.createType([i32, i32, i32]), i32, [i32, i32], body);
		};
		helper('folio_xl', false);
		if (options.dirty || options.trace) helper('folio_xl_w', true);
	}

	// bulk memory: copy and fill are host calls that check the whole range first; init is a helper per
	// segment that checks, then initializes one page run at a time at the address the table gives
	const bulkUsed = new Set<string>();
	const bulkImport = (key: 'copy' | 'fill' | 'range') => {
		if (!bulkUsed.has(key))
			mod.addFunctionImport(
				`folio_${key}`,
				'folio',
				key,
				binaryen.createType(key === 'range' ? [i32, i32] : [i32, i32, i32]),
				binaryen.none
			);
		bulkUsed.add(key);
		return `folio_${key}`;
	};
	let segments: Map<string, { passive: boolean; length: number }> | undefined;
	const segmentInfo = (name: string) => {
		if (!segments) {
			segments = new Map();
			// the package typings lack the data segment readers
			const m = mod as any;
			for (let k = 0, n = m.getNumDataSegments(); k < n; k++) {
				const ref = m.getDataSegmentByIndex(k);
				try {
					const info = m.getDataSegmentInfo(ref);
					segments.set(info.name, {
						passive: !!info.passive,
						length: info.data.byteLength
					});
				} catch {
					// binaryen aborts reading the offset of an active segment that is not a constant
					segments.set(String(ref), { passive: false, length: 0 });
				}
			}
		}
		return segments.get(name) ?? { passive: false, length: 0 };
	};
	// a segment reads as empty once dropped; an active segment starts dropped
	const dropped = new Map<string, string>();
	const droppedGlobal = (segment: string) => {
		let name = dropped.get(segment);
		if (!name) {
			name = `__folio_dropped_${segment}`;
			dropped.set(segment, name);
			const live = segmentInfo(segment).passive || options.passiveData;
			mod.addGlobal(name, i32, true, mod.i32.const(live ? 0 : 1));
		}
		return name;
	};
	const initHelpers = new Map<string, string>();
	const initHelper = (segment: string): string => {
		const name = `folio_init_${segment}`;
		if (initHelpers.has(segment)) return name;
		initHelpers.set(segment, name);
		const get = (k: number) => mod.local.get(k, i32);
		const [d, s, n, done, run, p, delta] = [0, 1, 2, 3, 4, 5, 6];
		const length = mod.if(
			mod.global.get(droppedGlobal(segment), i32),
			mod.i32.const(0),
			mod.i32.const(segmentInfo(segment).length | 0)
		);
		const end = () => mod.i32.add(get(s), get(n));
		const left = () => mod.i32.sub(get(n), get(done));
		const inPage = () =>
			mod.i32.sub(
				mod.i32.const(LAST_BYTE_OF_PAGE),
				mod.i32.and(get(p), mod.i32.const(pageMask))
			);
		const body = mod.block(null, [
			// the source range, with a wrapped sum counted as out of range
			mod.if(
				mod.i32.or(mod.i32.lt_u(end(), get(s)), mod.i32.gt_u(end(), length)),
				mod.unreachable()
			),
			mod.call(bulkImport('range'), [get(d), get(n)], binaryen.none),
			mod.local.set(done, mod.i32.const(0)),
			mod.block('out', [
				mod.loop(
					'again',
					mod.block(null, [
						mod.br('out', mod.i32.ge_u(get(done), get(n))),
						mod.local.set(p, mod.i32.add(get(d), get(done))),
						mod.local.set(
							run,
							mod.select(mod.i32.lt_u(left(), inPage()), left(), inPage())
						),
						mod.local.set(
							delta,
							mod.call(
								options.dirty ? imports.slowWrite : imports.slow,
								[get(p), mod.i32.const(0), get(run)],
								i32
							)
						),
						mod.memory.init(
							segment,
							mod.i32.add(get(p), get(delta)),
							mod.i32.add(get(s), get(done)),
							get(run)
						),
						mod.local.set(done, mod.i32.add(get(done), get(run))),
						mod.br('again')
					])
				)
			])
		]);
		mod.addFunction(
			name,
			binaryen.createType([i32, i32, i32]),
			binaryen.none,
			[i32, i32, i32, i32],
			body
		);
		return name;
	};

	const spValue = (e: number): boolean =>
		binaryen.getExpressionId(e) === binaryen.GlobalGetId &&
		binaryen.GlobalGet.getName(e) === spName;
	const constOf = (e: number): number | undefined =>
		binaryen.getExpressionId(e) === binaryen.ConstId && binaryen.getExpressionType(e) === i32
			? binaryen.Const.getValueI32(e)
			: undefined;

	const numFunctions = mod.getNumFunctions();
	for (let index = 0; index < numFunctions; index++) {
		const fn = mod.getFunctionByIndex(index);
		const body = binaryen.Function.getBody(fn);
		if (!body) continue;
		const fname = binaryen.Function.getName(fn);
		if (fname === 'folio_xl' || fname === 'folio_xl_w') continue;
		const numParams = binaryen.expandType(binaryen.Function.getParams(fn)).length;

		// locals whose every assignment is the stack pointer plus or minus a constant
		const stackLocals = new Set<number>();
		if (exempt) {
			const assigns: [number, number][] = [];
			const gather = (e: number) => {
				const id = binaryen.getExpressionId(e);
				if (id === binaryen.LocalSetId)
					assigns.push([binaryen.LocalSet.getIndex(e), binaryen.LocalSet.getValue(e)]);
				children(e, id, (c) => gather(c), unknown);
			};
			gather(body);
			const params = new Set<number>();
			for (let k = 0; k < numParams; k++) params.add(k);
			const derived = (e: number): boolean => {
				const id = binaryen.getExpressionId(e);
				if (spValue(e)) return true;
				if (id === binaryen.LocalGetId)
					return stackLocals.has(binaryen.LocalGet.getIndex(e));
				if (id === binaryen.LocalSetId) return derived(binaryen.LocalSet.getValue(e));
				if (id === binaryen.BinaryId) {
					const op = binaryen.Binary.getOp(e);
					const left = binaryen.Binary.getLeft(e);
					const right = binaryen.Binary.getRight(e);
					if (op === binaryen.AddInt32 || op === binaryen.SubInt32)
						return derived(left) && constOf(right) !== undefined;
				}
				return false;
			};
			const candidates = new Set<number>(
				assigns.map((x) => x[0]).filter((k) => !params.has(k))
			);
			for (;;) {
				let changed = false;
				for (const k of candidates) {
					if (stackLocals.has(k)) continue;
					if (assigns.filter((x) => x[0] === k).every((x) => derived(x[1]))) {
						stackLocals.add(k);
						changed = true;
					}
				}
				if (!changed) break;
			}
		}

		const isStackPtr = (e: number): boolean => {
			if (spValue(e)) return true;
			const id = binaryen.getExpressionId(e);
			if (id === binaryen.LocalGetId) return stackLocals.has(binaryen.LocalGet.getIndex(e));
			if (id === binaryen.BinaryId) {
				const op = binaryen.Binary.getOp(e);
				if (op === binaryen.AddInt32 || op === binaryen.SubInt32)
					return (
						isStackPtr(binaryen.Binary.getLeft(e)) &&
						constOf(binaryen.Binary.getRight(e)) !== undefined
					);
			}
			return false;
		};

		let fnCache = false;
		const vars = new Map<string, number>();
		const named = (name: string, type: number) => {
			const k = `${name}:${type}`;
			if (!vars.has(k)) vars.set(k, binaryen._BinaryenFunctionAddVar(fn, type));
			return vars.get(k)!;
		};
		const P = () => named('p', i32);
		const A = () => named('a', i32);
		const E = () => named('e', i32);
		const get = (k: number, type = i32) => mod.local.get(k, type);

		// the lookup of the address held in local P, offset o, into local `dest`
		const lookup = (
			o: number,
			bytes: number,
			straddle: boolean,
			dest: number,
			pLocal: number,
			write = false
		): number[] => {
			const out: number[] = [];
			let a: () => number = () => get(pLocal);
			if (o !== 0) {
				const aLocal = A();
				out.push(mod.local.set(aLocal, mod.i32.add(get(pLocal), mod.i32.const(o))));
				a = () => get(aLocal);
			}
			// one test for a missing page, an address that wrapped past 4 GiB and a page crossing
			let slow = mod.i32.eq(get(dest), mod.i32.const(MISS_ENTRY));
			if (o !== 0) slow = mod.i32.or(slow, mod.i32.lt_u(a(), get(pLocal)));
			if (straddle)
				slow = mod.i32.or(
					slow,
					mod.i32.gt_u(
						mod.i32.and(a(), mod.i32.const(pageMask)),
						mod.i32.const(LAST_BYTE_OF_PAGE - bytes)
					)
				);
			out.push(mod.local.set(dest, tableLoad(a, write)));
			out.push(
				mod.if(
					slow,
					mod.local.set(
						dest,
						slowCall(() => get(pLocal), o, bytes, write)
					)
				)
			);
			return out;
		};

		const needsStraddle = (bytes: number, align: number) =>
			bytes > 1 && !(options.trustAlign && align >= bytes);

		const missCount = (): number[] =>
			options.count
				? [
						mod.global.set(
							counters.miss!,
							mod.i32.add(mod.global.get(counters.miss!, i32), mod.i32.const(1))
						)
					]
				: [];

		// the table path, behind a one-entry cache when the site can use one
		const tablePath = (
			p: number,
			o: number,
			bytes: number,
			align: number,
			write = false
		): number => {
			const straddle = needsStraddle(bytes, align);
			// a hit needs p and p + o inside the cached page, so no wrapped sum can hit
			const window = LAST_BYTE_OF_PAGE + 1 - bytes - o;
			if (!options.cache || window < 1) {
				const e = E();
				return mod.block(
					null,
					[...lookup(o, bytes, straddle, e, p, write), mod.i32.add(get(p), get(e))],
					i32
				);
			}
			stats.cacheSites++;
			let base: () => number;
			let delta: () => number;
			let save: (page: number) => number[];
			let dest: number;
			if (options.cache === 'function') {
				fnCache = true;
				const cb = named('cb', i32);
				const cd = named('cd', i32);
				base = () => get(cb);
				delta = () => get(cd);
				dest = cd;
				save = (page) => [mod.local.set(cb, page)];
			} else {
				const gb = `__folio_cb${siteCount}`;
				const gd = `__folio_cd${siteCount++}`;
				mod.addGlobal(gb, i32, true, mod.i32.const(CACHE_EMPTY));
				mod.addGlobal(gd, i32, true, mod.i32.const(0));
				base = () => mod.global.get(gb, i32);
				delta = () => mod.global.get(gd, i32);
				dest = E();
				save = (page) => [mod.global.set(gb, page), mod.global.set(gd, get(dest))];
			}
			const page = o !== 0 ? get(A()) : get(p);
			return mod.block(
				null,
				[
					mod.if(
						mod.i32.ge_u(mod.i32.sub(get(p), base()), mod.i32.const(window)),
						mod.block(null, [
							...lookup(o, bytes, straddle, dest, p),
							...save(mod.i32.and(page, mod.i32.const(-LAST_BYTE_OF_PAGE))),
							...missCount()
						])
					),
					mod.i32.add(get(p), delta())
				],
				i32
			);
		};

		const translated = (
			ptr: number,
			o: number,
			bytes: number,
			align: number,
			write = false
		): number => {
			if (shape === 'call' || (hybrid && !options.hot!.has(fname))) {
				if (hybrid) stats.callSites++;
				return mod.call(
					write ? 'folio_xl_w' : 'folio_xl',
					[ptr, mod.i32.const(o), mod.i32.const(bytes)],
					i32
				);
			}
			// a pointer that is already a local is used where it is
			const direct =
				binaryen.getExpressionId(ptr) === binaryen.LocalGetId
					? binaryen.LocalGet.getIndex(ptr)
					: undefined;
			const p = direct ?? P();
			const set = direct === undefined ? [mod.local.set(p, ptr)] : [];
			if (hybrid) {
				stats.inlineSites++;
				// below the bound the access wholly sits under idtop, so its delta is 0
				const bound = idtop - o - bytes + 1;
				const table = tablePath(p, o, bytes, align, write);
				if (bound <= 0) return mod.block(null, [...set, table], i32);
				return mod.block(
					null,
					[...set, mod.if(mod.i32.ge_u(get(p), mod.i32.const(bound | 0)), table, get(p))],
					i32
				);
			}
			// an arena hit leaves the address as it is; o below lo keeps a wrapped sum out
			let outside: number | undefined;
			for (const { lo, size } of arenas) {
				if (o >= lo) continue;
				const out = mod.i32.ge_u(
					mod.i32.add(get(p), mod.i32.const((o - lo) | 0)),
					mod.i32.const((size - bytes + 1) | 0)
				);
				outside = outside === undefined ? out : mod.i32.and(outside, out);
			}
			if (outside === undefined)
				return mod.block(null, [...set, tablePath(p, o, bytes, align, write)], i32);
			stats.arenaSites++;
			const miss = mod.block(
				null,
				[...(options.cache ? [] : missCount()), tablePath(p, o, bytes, align)],
				i32
			);
			return mod.block(null, [...set, mod.if(outside, miss, get(p))], i32);
		};

		const counted = (cls: Class | 'member', ptr: number): number => {
			if (!options.count) return ptr;
			const name = counters[cls]!;
			return mod.block(
				null,
				[
					mod.global.set(name, mod.i32.add(mod.global.get(name, i32), mod.i32.const(1))),
					ptr
				],
				i32
			);
		};

		const census = options.census;
		let analysis = new Map<number, ElideSite>();
		const siteOf = (e: number) => {
			const site = options.groups ? analysis.get(e) : undefined;
			return site && site.shape !== 'other' ? site : undefined;
		};
		const groupDelta = new Map<ElideSite, number>();
		const groupTranslated = (site: ElideSite, ptr: number): number => {
			if (site.sound === 'member') {
				const gd = groupDelta.get(site.lead!);
				if (gd === undefined)
					throw new Error(`folio.translate: group member before its leader in ${fname}`);
				stats.groupSites++;
				return counted('member', mod.i32.add(ptr, get(gd)));
			}
			const direct =
				binaryen.getExpressionId(ptr) === binaryen.LocalGetId
					? binaryen.LocalGet.getIndex(ptr)
					: undefined;
			const p = direct ?? P();
			const set = direct === undefined ? [mod.local.set(p, ptr)] : [];
			const gd = binaryen._BinaryenFunctionAddVar(fn, i32);
			groupDelta.set(site, gd);
			const span = site.hi! - site.lo!;
			return mod.block(
				null,
				[...set, ...lookup(site.lo!, span, span > 1, gd, p), mod.i32.add(get(p), get(gd))],
				i32
			);
		};
		const access = (
			e: number,
			ptr: number,
			o: number,
			bytes: number,
			align: number,
			write = false
		) => {
			const site = siteOf(e);
			return site ? groupTranslated(site, ptr) : translated(ptr, o, bytes, align, write);
		};
		const tally = (e: number, ptr: number): number => {
			const { expr, lead, ...site } = analysis.get(e)!;
			void expr;
			void lead;
			const id = census!.sites.length;
			census!.sites.push({ ...site, id, fn: index });
			const slot = mod.i32.const(census!.base + 4 * id);
			return mod.block(
				null,
				[
					mod.i32.store(
						0,
						4,
						slot,
						mod.i32.add(
							mod.i32.load(0, 4, mod.i32.const(census!.base + 4 * id)),
							mod.i32.const(1)
						)
					),
					ptr
				],
				i32
			);
		};

		interface Plan {
			keys: Map<string, Key>;
		}
		let plan: Plan | undefined;

		const keyOf = (ptr: number, o: number) => {
			const id = binaryen.getExpressionId(ptr);
			if (id === binaryen.LocalGetId)
				return { base: binaryen.LocalGet.getIndex(ptr), add: 0, o };
			if (id === binaryen.BinaryId && binaryen.Binary.getOp(ptr) === binaryen.AddInt32) {
				const left = binaryen.Binary.getLeft(ptr);
				const c = constOf(binaryen.Binary.getRight(ptr));
				if (binaryen.getExpressionId(left) === binaryen.LocalGetId && c !== undefined)
					return { base: binaryen.LocalGet.getIndex(left), add: c, o };
			}
			return undefined;
		};

		const classify = (ptr: number, o: number, bytes: number): Class => {
			if (options.floor) return 'static';
			if (exempt) {
				const c = constOf(ptr);
				if (c !== undefined && (c >>> 0) + o + bytes <= staticLimit) return 'static';
				if (o < 65536 && isStackPtr(ptr)) return 'stack';
			}
			if (hybrid) {
				const c = constOf(ptr);
				if (c !== undefined && (c >>> 0) + o + bytes <= idtop) {
					stats.idtopSites++;
					return 'static';
				}
			}
			if (plan) {
				const k = keyOf(ptr, o);
				if (k && plan.keys.has(`${k.base}:${k.add}:${k.o}`)) return 'hoisted';
			}
			return 'checked';
		};

		const analyzeLoop = (loop: number): Plan | undefined => {
			const written = new Set<number>();
			const sites: { ptr: number; o: number; bytes: number; align: number; e: number }[] = [];
			let ok = true;
			const scan = (e: number) => {
				if (!ok) return;
				const id = binaryen.getExpressionId(e);
				if (id === binaryen.LoopId && e !== loop) ok = false;
				else if (
					id === binaryen.CallId ||
					id === binaryen.CallIndirectId ||
					id === binaryen.MemoryGrowId ||
					memoryOps().has(id)
				)
					ok = false;
				else if (id === binaryen.LocalSetId) written.add(binaryen.LocalSet.getIndex(e));
				else if (id === binaryen.LoadId)
					sites.push({
						e,
						ptr: binaryen.Load.getPtr(e),
						o: binaryen.Load.getOffset(e),
						bytes: binaryen.Load.getBytes(e),
						align: binaryen.Load.getAlign(e)
					});
				else if (id === binaryen.StoreId)
					sites.push({
						e,
						ptr: binaryen.Store.getPtr(e),
						o: binaryen.Store.getOffset(e),
						bytes: binaryen.Store.getBytes(e),
						align: binaryen.Store.getAlign(e)
					});
				children(e, id, (c) => scan(c), unknown);
			};
			scan(loop);
			if (!ok) return undefined;
			const keys = new Map<string, Key>();
			for (const s of sites) {
				if (binaryen.getExpressionType(s.ptr) === binaryen.unreachable) return undefined;
				if (s.bytes > 8) return undefined;
				if (exempt) {
					const c = constOf(s.ptr);
					if (c !== undefined && (c >>> 0) + s.o + s.bytes <= staticLimit) continue;
					if (s.o < 65536 && isStackPtr(s.ptr)) continue;
				}
				const k = keyOf(s.ptr, s.o);
				if (!k || written.has(k.base)) return undefined;
				const name = `${k.base}:${k.add}:${k.o}`;
				const prior = keys.get(name);
				const straddle = needsStraddle(s.bytes, s.align);
				if (prior) {
					prior.bytes = Math.max(prior.bytes, s.bytes);
					prior.straddle ||= straddle;
				} else
					keys.set(name, {
						base: k.base,
						add: k.add,
						offset: k.o,
						bytes: s.bytes,
						straddle,
						local: -1
					});
			}
			return keys.size ? { keys } : undefined;
		};

		// a later key's fault can evict the frame an earlier key took, so the deltas are compared with
		// the table and every key is looked up again until they agree; nothing runs the pager in the loop
		let settleCount = 0;
		const settle = (keys: Key[]): number => {
			const rounds = named('hn', i32);
			const again = `folio_settle${settleCount++}`;
			const baseOf = (key: Key) =>
				key.add ? mod.i32.add(get(key.base), mod.i32.const(key.add)) : get(key.base);
			const entryAt = (key: Key, extra: number) =>
				tableLoad(() =>
					mod.i32.add(get(key.base), mod.i32.const((key.add + key.offset + extra) | 0))
				);
			const agrees = (key: Key) => {
				const first = mod.i32.eq(entryAt(key, 0), get(key.local));
				return key.straddle
					? mod.i32.and(first, mod.i32.eq(entryAt(key, key.bytes - 1), get(key.local)))
					: first;
			};
			const all = keys.map(agrees).reduce((a, b) => mod.i32.and(a, b));
			return mod.block(null, [
				mod.local.set(rounds, mod.i32.const(0)),
				mod.loop(
					again,
					mod.if(
						mod.i32.eqz(all),
						mod.block(null, [
							mod.local.set(rounds, mod.i32.add(get(rounds), mod.i32.const(1))),
							mod.if(
								mod.i32.gt_u(get(rounds), mod.i32.const(SETTLE_ROUNDS)),
								mod.block(null, [
									mod.drop(
										slowCall(() => mod.i32.const(-1), 1, SETTLE_BOUND_BYTES)
									),
									mod.unreachable()
								])
							),
							...keys.map((key) =>
								mod.local.set(
									key.local,
									slowCall(() => baseOf(key), key.offset, key.bytes)
								)
							),
							mod.br(again)
						])
					)
				)
			]);
		};

		const stackBound = (e: number, set: Setter) => {
			// pinned stack window: the new stack pointer must stay at or above the floor
			const value = binaryen.GlobalSet.getValue(e);
			if (binaryen.getExpressionId(value) === binaryen.BinaryId) {
				const op = binaryen.Binary.getOp(value);
				if (op === binaryen.AddInt32) return;
			}
			const t = named('sp', i32);
			binaryen.GlobalSet.setValue(e, get(t));
			stats.prologueChecks++;
			set(
				mod.block(null, [
					mod.local.set(t, value),
					mod.if(
						mod.i32.lt_u(get(t), mod.i32.const(stackFloor)),
						mod.call(imports.stackMiss, [get(t)], binaryen.none)
					),
					e
				])
			);
		};

		const rewrite = (e: number, set: Setter): number => {
			const id = binaryen.getExpressionId(e);
			if (id === binaryen.LoadId) {
				const level = rewrite(binaryen.Load.getPtr(e), (x) => binaryen.Load.setPtr(e, x));
				stats.loads++;
				const ptr = binaryen.Load.getPtr(e);
				if (binaryen.getExpressionType(ptr) === binaryen.unreachable) return level;
				const o = binaryen.Load.getOffset(e);
				const bytes = binaryen.Load.getBytes(e);
				const cls = classify(ptr, o, bytes);
				stats.sites[cls]++;
				if (census && cls === 'checked') binaryen.Load.setPtr(e, tally(e, ptr));
				else if (cls === 'checked')
					binaryen.Load.setPtr(
						e,
						counted(cls, access(e, ptr, o, bytes, binaryen.Load.getAlign(e)))
					);
				else if (cls === 'hoisted') {
					const k = keyOf(ptr, o)!;
					const key = plan!.keys.get(`${k.base}:${k.add}:${k.o}`)!;
					binaryen.Load.setPtr(e, counted(cls, mod.i32.add(ptr, get(key.local))));
				} else binaryen.Load.setPtr(e, counted(cls, ptr));
				return level;
			}
			if (id === binaryen.StoreId) {
				const ptrLevel = rewrite(binaryen.Store.getPtr(e), (x) =>
					binaryen.Store.setPtr(e, x)
				);
				const valueLevel = rewrite(binaryen.Store.getValue(e), (x) =>
					binaryen.Store.setValue(e, x)
				);
				stats.stores++;
				const ptr = binaryen.Store.getPtr(e);
				const value = binaryen.Store.getValue(e);
				const valueType = binaryen.getExpressionType(value);
				const level = Math.max(ptrLevel, valueLevel);
				if (
					binaryen.getExpressionType(ptr) === binaryen.unreachable ||
					valueType === binaryen.unreachable
				)
					return level;
				const o = binaryen.Store.getOffset(e);
				const bytes = binaryen.Store.getBytes(e);
				const cls = classify(ptr, o, bytes);
				stats.sites[cls]++;
				if (cls === 'stack' || cls === 'static') {
					binaryen.Store.setPtr(e, counted(cls, ptr));
					return level;
				}
				if (cls === 'hoisted') {
					const k = keyOf(ptr, o)!;
					const key = plan!.keys.get(`${k.base}:${k.add}:${k.o}`)!;
					binaryen.Store.setPtr(e, counted(cls, mod.i32.add(ptr, get(key.local))));
					return level;
				}
				if (census) {
					binaryen.Store.setPtr(e, tally(e, ptr));
					return level;
				}
				const vid = binaryen.getExpressionId(value);
				const simple =
					vid === binaryen.ConstId ||
					vid === binaryen.LocalGetId ||
					vid === binaryen.GlobalGetId;
				const align = binaryen.Store.getAlign(e);
				if (simple || siteOf(e)?.sound === 'member') {
					binaryen.Store.setPtr(
						e,
						counted(
							cls,
							access(e, ptr, o, bytes, align, !!options.dirty || !!options.trace)
						)
					);
					return level;
				}
				// translate after the value, so a miss inside the value cannot invalidate the frame
				const depth = valueLevel + 1;
				const tp = named(`sp${depth}`, i32);
				const tv = named(`sv${depth}`, valueType);
				binaryen.Store.setPtr(
					e,
					counted(
						cls,
						access(e, get(tp), o, bytes, align, !!options.dirty || !!options.trace)
					)
				);
				binaryen.Store.setValue(e, get(tv, valueType));
				set(mod.block(null, [mod.local.set(tp, ptr), mod.local.set(tv, value), e]));
				return depth;
			}
			if (id === binaryen.DataDropId) {
				const name = binaryen.DataDrop.getSegment(e);
				set(mod.block(null, [mod.global.set(droppedGlobal(name), mod.i32.const(1)), e]));
				return 0;
			}
			if (
				id === binaryen.MemoryCopyId ||
				id === binaryen.MemoryFillId ||
				id === binaryen.MemoryInitId
			) {
				let level = 0;
				children(e, id, (c, s) => (level = Math.max(level, rewrite(c, s))), unknown);
				const ns =
					id === binaryen.MemoryCopyId
						? binaryen.MemoryCopy
						: id === binaryen.MemoryFillId
							? binaryen.MemoryFill
							: binaryen.MemoryInit;
				if (options.trace) {
					unknown.add(
						id === binaryen.MemoryCopyId
							? 'memory.copy'
							: id === binaryen.MemoryFillId
								? 'memory.fill'
								: 'memory.init'
					);
					return level;
				}
				const size = ns.getSize(e);
				if (id === binaryen.MemoryInitId)
					set(
						mod.call(
							initHelper(ns.getSegment(e)),
							[ns.getDest(e), ns.getOffset(e), size],
							binaryen.none
						)
					);
				else
					set(
						mod.call(
							bulkImport(id === binaryen.MemoryCopyId ? 'copy' : 'fill'),
							[
								ns.getDest(e),
								id === binaryen.MemoryCopyId ? ns.getSource(e) : ns.getValue(e),
								size
							],
							binaryen.none
						)
					);
				return level;
			}
			const op = memoryOp(e, id);
			if (!op && memoryOps().has(id)) unknown.add('simd memory access');
			if (op) {
				let level = 0;
				children(e, id, (c, s) => (level = Math.max(level, rewrite(c, s))), unknown);
				const ptr = op.ptr();
				if (
					binaryen.getExpressionType(ptr) === binaryen.unreachable ||
					op.values.some(
						(v) => binaryen.getExpressionType(v.get()) === binaryen.unreachable
					)
				)
					return level;
				if (op.write) stats.stores++;
				else stats.loads++;
				const cls = classify(ptr, op.offset, op.bytes);
				stats.sites[cls]++;
				if (census) {
					unknown.add(op.name);
					return level;
				}
				if (cls === 'stack' || cls === 'static') {
					op.setPtr(counted(cls, ptr));
					return level;
				}
				const dirtyWrite = op.write && (!!options.dirty || !!options.trace);
				const simple = op.values.every((v) => {
					const vid = binaryen.getExpressionId(v.get());
					return (
						vid === binaryen.ConstId ||
						vid === binaryen.LocalGetId ||
						vid === binaryen.GlobalGetId
					);
				});
				if (simple) {
					op.setPtr(
						counted(cls, translated(ptr, op.offset, op.bytes, op.align, dirtyWrite))
					);
					return level;
				}
				// translate after the operands, so a miss inside one cannot invalidate the frame
				const depth = level + 1;
				const tp = named(`sp${depth}`, i32);
				const saves = [mod.local.set(tp, ptr)];
				op.values.forEach((v, k) => {
					const type = binaryen.getExpressionType(v.get());
					const tv = named(`sv${depth}_${k}`, type);
					saves.push(mod.local.set(tv, v.get()));
					v.set(get(tv, type));
				});
				op.setPtr(
					counted(cls, translated(get(tp), op.offset, op.bytes, op.align, dirtyWrite))
				);
				set(mod.block(null, [...saves, e], binaryen.getExpressionType(e)));
				return depth;
			}
			if (id === binaryen.LoopId && options.hoist && !plan) {
				const found = analyzeLoop(e);
				if (found) {
					plan = found;
					const pre: number[] = [];
					for (const key of found.keys.values()) {
						key.local = binaryen._BinaryenFunctionAddVar(fn, i32);
						const p = P();
						const base = get(key.base);
						pre.push(
							mod.local.set(
								p,
								key.add ? mod.i32.add(base, mod.i32.const(key.add)) : base
							),
							...lookup(key.offset, key.bytes, key.straddle, key.local, p)
						);
						stats.hoistedKeys++;
					}
					if (found.keys.size > 1) pre.push(settle([...found.keys.values()]));
					stats.hoistedLoops++;
					const level = rewrite(binaryen.Loop.getBody(e), (x) =>
						binaryen.Loop.setBody(e, x)
					);
					plan = undefined;
					set(mod.block(null, [...pre, e], binaryen.getExpressionType(e)));
					return level;
				}
			}
			if (id === binaryen.GlobalSetId && exempt) {
				const level = rewrite(binaryen.GlobalSet.getValue(e), (x) =>
					binaryen.GlobalSet.setValue(e, x)
				);
				if (binaryen.GlobalSet.getName(e) === spName) stackBound(e, set);
				return level;
			}
			let level = 0;
			children(e, id, (c, s) => (level = Math.max(level, rewrite(c, s))), unknown);
			return level;
		};

		if (census || options.groups)
			analysis = new Map(
				analyzeElision(
					body,
					(_e, ptr, o, bytes) => classify(ptr, o, bytes) === 'checked',
					unknown
				).map((s) => [s.expr, s])
			);
		rewrite(body, (x) => binaryen.Function.setBody(fn, x));
		if (fnCache) {
			const rewritten = binaryen.Function.getBody(fn);
			binaryen.Function.setBody(
				fn,
				mod.block(
					null,
					[mod.local.set(named('cb', i32), mod.i32.const(CACHE_EMPTY)), rewritten],
					binaryen.getExpressionType(rewritten)
				)
			);
		}
	}
	if (unknown.size) throw new TranslateRefusal([...unknown].sort());
	const active: ActiveSegment[] = [];
	if (options.passiveData) {
		if (mod.getFunction(INIT_DATA) || mod.getExport(INIT_DATA))
			throw new TranslateRefusal([`${INIT_DATA} already exists`]);
		// the package typings lack the data segment readers
		const segments = mod as any;
		for (let k = 0, n = segments.getNumDataSegments(); k < n; k++) {
			let info;
			try {
				info = segments.getDataSegmentInfo(mod.getDataSegmentByIndex(k));
			} catch {
				// binaryen aborts reading the offset of a segment that is not a constant
				throw new TranslateRefusal(['passiveData: non-constant segment offset']);
			}
			if (!info.passive)
				active.push({
					index: k,
					name: info.name,
					offset: info.offset,
					length: info.data.byteLength
				});
		}
		const steps = active.flatMap((s) => [
			mod.memory.init(
				s.name,
				mod.i32.const(s.offset | 0),
				mod.i32.const(0),
				mod.i32.const(s.length)
			),
			mod.data.drop(s.name),
			...(dropped.has(s.name) ? [mod.global.set(dropped.get(s.name)!, mod.i32.const(1))] : [])
		]);
		mod.addFunction(
			INIT_DATA,
			binaryen.none,
			binaryen.none,
			[],
			steps.length ? mod.block(null, steps) : mod.nop()
		);
		mod.addFunctionExport(INIT_DATA, INIT_DATA);
	}
	if (!mod.validate()) throw new TypeError('folio.translate produced an invalid module');
	let bytes = mod.emitBinary();
	if (options.passiveData) bytes = makeSegmentsPassive(bytes, active);
	stats.bytesOut = bytes.length;
	const declared = options.trace
		? ['folio.touch']
		: ['folio.slow', ...(options.dirty ? ['folio.slow_w'] : [])];
	const bulk = ['copy', 'fill', 'range'].filter((k) => bulkUsed.has(k)).map((k) => `folio.${k}`);
	return { bytes, stats, imports: [...declared, 'folio.stack_miss', ...bulk] };
}

const INIT_DATA = 'folio_init_data';

interface MemoryOp {
	name: string;
	ptr(): number;
	setPtr(x: number): void;
	offset: number;
	bytes: number;
	align: number;
	write: boolean;
	/** the operands other than the address, in evaluation order */
	values: { get(): number; set(x: number): void }[];
}

// the offset immediate of an atomic wait or notify, which the package reads only through the text form
function textOffset(e: number): number {
	const ns =
		binaryen.getExpressionId(e) === binaryen.AtomicWaitId
			? binaryen.AtomicWait
			: binaryen.AtomicNotify;
	return Number(/ offset=(\d+)/.exec(ns.toText(e).split('\n')[0]!)?.[1] ?? 0);
}

let simdBytes: Map<number, number> | undefined;

// the access kinds beyond plain loads and stores that carry an address
function memoryOp(e: number, id: number): MemoryOp | undefined {
	const b = binaryen;
	if (id === b.AtomicRMWId) {
		const ns = b.AtomicRMW;
		return {
			name: 'atomics',
			ptr: () => ns.getPtr(e),
			setPtr: (x) => ns.setPtr(e, x),
			offset: ns.getOffset(e),
			bytes: ns.getBytes(e),
			align: ns.getBytes(e),
			write: true,
			values: [{ get: () => ns.getValue(e), set: (x) => ns.setValue(e, x) }]
		};
	}
	if (id === b.AtomicCmpxchgId) {
		const ns = b.AtomicCmpxchg;
		return {
			name: 'atomics',
			ptr: () => ns.getPtr(e),
			setPtr: (x) => ns.setPtr(e, x),
			offset: ns.getOffset(e),
			bytes: ns.getBytes(e),
			align: ns.getBytes(e),
			write: true,
			values: [
				{ get: () => ns.getExpected(e), set: (x) => ns.setExpected(e, x) },
				{ get: () => ns.getReplacement(e), set: (x) => ns.setReplacement(e, x) }
			]
		};
	}
	if (id === b.AtomicWaitId) {
		const ns = b.AtomicWait;
		const bytes = ns.getExpectedType(e) === b.i64 ? 8 : 4;
		return {
			name: 'atomics',
			ptr: () => ns.getPtr(e),
			setPtr: (x) => ns.setPtr(e, x),
			offset: textOffset(e),
			bytes,
			align: bytes,
			write: false,
			values: [
				{ get: () => ns.getExpected(e), set: (x) => ns.setExpected(e, x) },
				{ get: () => ns.getTimeout(e), set: (x) => ns.setTimeout(e, x) }
			]
		};
	}
	if (id === b.AtomicNotifyId) {
		const ns = b.AtomicNotify;
		return {
			name: 'atomics',
			ptr: () => ns.getPtr(e),
			setPtr: (x) => ns.setPtr(e, x),
			offset: textOffset(e),
			bytes: 4,
			align: 4,
			write: false,
			values: [{ get: () => ns.getNotifyCount(e), set: (x) => ns.setNotifyCount(e, x) }]
		};
	}
	if (id !== b.SIMDLoadId && id !== b.SIMDLoadStoreLaneId) return undefined;
	simdBytes ??= new Map<number, number>([
		[b.Load8SplatVec128, 1],
		[b.Load16SplatVec128, 2],
		[b.Load32SplatVec128, 4],
		[b.Load64SplatVec128, 8],
		[b.Load8x8SVec128, 8],
		[b.Load8x8UVec128, 8],
		[b.Load16x4SVec128, 8],
		[b.Load16x4UVec128, 8],
		[b.Load32x2SVec128, 8],
		[b.Load32x2UVec128, 8],
		[b.Load32ZeroVec128, 4],
		[b.Load64ZeroVec128, 8],
		[b.Load8LaneVec128, 1],
		[b.Load16LaneVec128, 2],
		[b.Load32LaneVec128, 4],
		[b.Load64LaneVec128, 8],
		[b.Store8LaneVec128, 1],
		[b.Store16LaneVec128, 2],
		[b.Store32LaneVec128, 4],
		[b.Store64LaneVec128, 8]
	]);
	if (id === b.SIMDLoadId) {
		const ns = b.SIMDLoad;
		const bytes = simdBytes.get(ns.getOp(e));
		if (bytes === undefined) return undefined;
		return {
			name: 'simd memory access',
			ptr: () => ns.getPtr(e),
			setPtr: (x) => ns.setPtr(e, x),
			offset: ns.getOffset(e),
			bytes,
			align: ns.getAlign(e),
			write: false,
			values: []
		};
	}
	const ns = b.SIMDLoadStoreLane;
	const bytes = simdBytes.get(ns.getOp(e));
	if (bytes === undefined) return undefined;
	return {
		name: 'simd memory access',
		ptr: () => ns.getPtr(e),
		setPtr: (x) => ns.setPtr(e, x),
		offset: ns.getOffset(e),
		bytes,
		align: ns.getAlign(e),
		write: !!ns.isStore(e),
		values: [{ get: () => ns.getVec(e), set: (x) => ns.setVec(e, x) }]
	};
}

interface ActiveSegment {
	index: number;
	name: string;
	offset: number;
	length: number;
}

// binaryen cannot turn an active segment passive and setMemory would drop the memory import, so
// the emitted data section is rewritten: flags 0 and 2 (active) become flag 1, the offset is dropped
function makeSegmentsPassive(bytes: Uint8Array, active: ActiveSegment[]): Uint8Array {
	let at = 8;
	const u32 = (): number => {
		let value = 0;
		let shift = 0;
		for (;;) {
			const b = bytes[at++]!;
			value += (b & 0x7f) * 2 ** shift;
			if (!(b & 0x80)) return value;
			shift += 7;
		}
	};
	const leb = (value: number): number[] => {
		const out: number[] = [];
		do {
			const b = value % 128;
			value = Math.floor(value / 128);
			out.push(value ? b | 0x80 : b);
		} while (value);
		return out;
	};
	while (at < bytes.length) {
		const idAt = at;
		const id = bytes[at++]!;
		const size = u32();
		const start = at;
		if (id !== 11) {
			at = start + size;
			continue;
		}
		const parts: Uint8Array[] = [];
		const count = u32();
		const flip = new Map(active.map((s) => [s.index, s]));
		for (let k = 0; k < count; k++) {
			const flags = u32();
			let offset: number | undefined;
			if (flags === 2 && u32() !== 0)
				throw new TranslateRefusal(['passiveData: segment of a second memory']);
			if (flags === 0 || flags === 2) {
				if (bytes[at++] !== 0x41)
					throw new TranslateRefusal(['passiveData: non-constant segment offset']);
				let value = 0;
				let shift = 0;
				for (;;) {
					const b = bytes[at++]!;
					value |= (b & 0x7f) << shift;
					shift += 7;
					if (!(b & 0x80)) {
						if (shift < 32 && b & 0x40) value |= -1 << shift;
						break;
					}
				}
				if (bytes[at++] !== 0x0b)
					throw new TranslateRefusal(['passiveData: non-constant segment offset']);
				offset = value >>> 0;
			}
			const length = u32();
			const data = bytes.subarray(at, at + length);
			at += length;
			const seg = flip.get(k);
			if (
				offset !== undefined &&
				(!seg || seg.length !== length || seg.offset >>> 0 !== offset)
			)
				throw new TranslateRefusal(['passiveData: segment order changed']);
			parts.push(Uint8Array.from([offset === undefined ? flags : 1, ...leb(length)]), data);
		}
		const body = new Uint8Array(parts.reduce((n, p) => n + p.length, 0));
		let pos = 0;
		for (const p of parts) {
			body.set(p, pos);
			pos += p.length;
		}
		const head = Uint8Array.from([11, ...leb(leb(count).length + body.length), ...leb(count)]);
		const tail = bytes.subarray(start + size);
		const out = new Uint8Array(idAt + head.length + body.length + tail.length);
		out.set(bytes.subarray(0, idAt));
		let w = idAt;
		out.set(head, w);
		w += head.length;
		out.set(body, w);
		w += body.length;
		out.set(tail, w);
		return out;
	}
	return bytes;
}

export interface SwapTranslateOptions {
	/**
	 * `call` (default) routes each access through one helper; `inline` expands the lookup; `hybrid` keeps
	 * the call shape and expands the lookup, behind an identity compare, in the functions named in `hot`.
	 * Hybrid is tested on synthetic modules only.
	 */
	shape?: 'call' | 'inline' | 'hybrid';
	/** stores check a write table, so only pages marked dirty take the write path */
	dirty?: boolean;
	/** log2 of the translation page, default 16 */
	pageShift?: number;
	/** address of the 65,536-entry i32 page table inside the module's memory */
	tableBase: number;
	/** address of the write table; required with `dirty` */
	writeTableBase?: number;
	/** constant addresses and stack-derived accesses stay untranslated */
	exempt?: boolean;
	/** constant addresses below this stay untranslated when `exempt` is set */
	staticLimit?: number;
	/** lowest stack pointer the stack window allows when `exempt` is set */
	stackFloor?: number;
	/** hybrid shape only: function names (as binaryen names them) that take the inline lookup; a name the module lacks is refused */
	hot?: ReadonlySet<string>;
	/** hybrid shape only: byte address below which every page is identity-mapped, so hot accesses under it skip the table; the layout must map those pages identity */
	idtop?: number;
	/**
	 * Active data segments become passive, applied and dropped by the exported `folio_init_data()` the
	 * host calls once. The output then needs bulk memory (`memory.init`, `data.drop`) in that function
	 * only; the translated code uses none, and input with bulk memory is still refused. Segment
	 * offsets must be constants, and the segments must sit in identity-mapped pages, because the
	 * init writes physical addresses. Tested on synthetic modules only.
	 */
	passiveData?: boolean;
	/** every access calls `folio.touch` and records itself instead of using the table; exclusive with `dirty` */
	trace?: boolean;
}

export interface SwapTranslation extends TranslatedModule {
	/** the page table the module expects, so a host can build a `Layout` */
	layoutHints: { pageShift: number; tableBase: number; writeTableBase?: number };
}

/**
 * Rewrites a Wasm module so each load and store checks a page table in its own memory before it
 * touches memory. Refuses modules with SIMD memory access, atomics, bulk memory or exceptions.
 */
export async function translateModule(
	wasm: Uint8Array,
	options: SwapTranslateOptions
): Promise<SwapTranslation> {
	if (options.shape === 'hybrid') {
		if (!options.hot || options.idtop === undefined)
			throw new TranslateRefusal(['hybrid needs hot and idtop']);
		if (options.trace) throw new TranslateRefusal(['trace and hybrid are exclusive']);
	} else if (options.hot || options.idtop !== undefined)
		throw new TranslateRefusal(['hot and idtop need shape hybrid']);
	const api = (await import('binaryen')).default;
	loadBinaryen(api);
	const result = translate(wasm, {
		shape: options.shape ?? 'call',
		dirty: options.dirty,
		pageShift: options.pageShift,
		tableBase: options.tableBase,
		writeTableBase: options.writeTableBase,
		exempt: options.exempt,
		staticLimit: options.staticLimit,
		stackFloor: options.stackFloor,
		trace: options.trace,
		hot: options.hot,
		idtop: options.idtop,
		passiveData: options.passiveData
	});
	return {
		...result,
		layoutHints: {
			pageShift: options.pageShift ?? 16,
			tableBase: options.tableBase,
			...(options.dirty ? { writeTableBase: options.writeTableBase } : {})
		}
	};
}
