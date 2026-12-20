type BinaryenApi = typeof import('binaryen').default;

// the package typings omit the expression namespaces and the C entry points the translation passes use
export let binaryen: any;

export type Setter = (expression: number) => void;
export type Visit = (child: number, set: Setter) => void;

export let refused: Record<number, string> = {};
let leaves = new Set<number>();
let ops = new Set<number>();

/** Expression kinds beyond plain loads and stores that reach memory and may run the pager. */
export const memoryOps = () => ops;

/** Binds the binaryen instance the passes read. Call it before any pass runs. */
export function loadBinaryen(api: BinaryenApi) {
	const b: any = api;
	binaryen = b;
	refused = { [b.TryId]: 'exception handling' };
	ops = new Set<number>([
		b.MemoryCopyId,
		b.MemoryFillId,
		b.MemoryInitId,
		b.AtomicRMWId,
		b.AtomicCmpxchgId,
		b.AtomicWaitId,
		b.AtomicNotifyId,
		b.SIMDLoadId,
		b.SIMDLoadStoreLaneId
	]);
	leaves = new Set<number>([
		b.ConstId,
		b.LocalGetId,
		b.GlobalGetId,
		b.MemorySizeId,
		b.NopId,
		b.UnreachableId,
		b.RefFuncId,
		b.DataDropId,
		b.AtomicFenceId
	]);
}

// every expression kind the walk knows; anything else is recorded and refused
export function children(e: number, id: number, visit: Visit, unknown: Set<string>) {
	switch (id) {
		case binaryen.BlockId:
			for (let k = 0, n = binaryen.Block.getNumChildren(e); k < n; k++)
				visit(binaryen.Block.getChildAt(e, k), (x) => binaryen.Block.setChildAt(e, k, x));
			return;
		case binaryen.IfId:
			visit(binaryen.If.getCondition(e), (x) => binaryen.If.setCondition(e, x));
			visit(binaryen.If.getIfTrue(e), (x) => binaryen.If.setIfTrue(e, x));
			if (binaryen.If.getIfFalse(e))
				visit(binaryen.If.getIfFalse(e), (x) => binaryen.If.setIfFalse(e, x));
			return;
		case binaryen.LoopId:
			visit(binaryen.Loop.getBody(e), (x) => binaryen.Loop.setBody(e, x));
			return;
		// the value of a branch runs before its condition
		case binaryen.BreakId:
			if (binaryen.Break.getValue(e))
				visit(binaryen.Break.getValue(e), (x) => binaryen.Break.setValue(e, x));
			if (binaryen.Break.getCondition(e))
				visit(binaryen.Break.getCondition(e), (x) => binaryen.Break.setCondition(e, x));
			return;
		case binaryen.SwitchId:
			if (binaryen.Switch.getValue(e))
				visit(binaryen.Switch.getValue(e), (x) => binaryen.Switch.setValue(e, x));
			visit(binaryen.Switch.getCondition(e), (x) => binaryen.Switch.setCondition(e, x));
			return;
		case binaryen.CallId:
			for (let k = 0, n = binaryen.Call.getNumOperands(e); k < n; k++)
				visit(binaryen.Call.getOperandAt(e, k), (x) => binaryen.Call.setOperandAt(e, k, x));
			return;
		case binaryen.CallIndirectId:
			for (let k = 0, n = binaryen.CallIndirect.getNumOperands(e); k < n; k++)
				visit(binaryen.CallIndirect.getOperandAt(e, k), (x) =>
					binaryen.CallIndirect.setOperandAt(e, k, x)
				);
			visit(binaryen.CallIndirect.getTarget(e), (x) => binaryen.CallIndirect.setTarget(e, x));
			return;
		case binaryen.LocalSetId:
			visit(binaryen.LocalSet.getValue(e), (x) => binaryen.LocalSet.setValue(e, x));
			return;
		case binaryen.GlobalSetId:
			visit(binaryen.GlobalSet.getValue(e), (x) => binaryen.GlobalSet.setValue(e, x));
			return;
		case binaryen.LoadId:
			visit(binaryen.Load.getPtr(e), (x) => binaryen.Load.setPtr(e, x));
			return;
		case binaryen.StoreId:
			visit(binaryen.Store.getPtr(e), (x) => binaryen.Store.setPtr(e, x));
			visit(binaryen.Store.getValue(e), (x) => binaryen.Store.setValue(e, x));
			return;
		case binaryen.UnaryId:
			visit(binaryen.Unary.getValue(e), (x) => binaryen.Unary.setValue(e, x));
			return;
		case binaryen.BinaryId:
			visit(binaryen.Binary.getLeft(e), (x) => binaryen.Binary.setLeft(e, x));
			visit(binaryen.Binary.getRight(e), (x) => binaryen.Binary.setRight(e, x));
			return;
		case binaryen.SelectId:
			visit(binaryen.Select.getIfTrue(e), (x) => binaryen.Select.setIfTrue(e, x));
			visit(binaryen.Select.getIfFalse(e), (x) => binaryen.Select.setIfFalse(e, x));
			visit(binaryen.Select.getCondition(e), (x) => binaryen.Select.setCondition(e, x));
			return;
		case binaryen.DropId:
			visit(binaryen.Drop.getValue(e), (x) => binaryen.Drop.setValue(e, x));
			return;
		case binaryen.ReturnId:
			if (binaryen.Return.getValue(e))
				visit(binaryen.Return.getValue(e), (x) => binaryen.Return.setValue(e, x));
			return;
		case binaryen.MemoryGrowId:
			visit(binaryen.MemoryGrow.getDelta(e), (x) => binaryen.MemoryGrow.setDelta(e, x));
			return;
		case binaryen.MemoryCopyId:
			visit(binaryen.MemoryCopy.getDest(e), (x) => binaryen.MemoryCopy.setDest(e, x));
			visit(binaryen.MemoryCopy.getSource(e), (x) => binaryen.MemoryCopy.setSource(e, x));
			visit(binaryen.MemoryCopy.getSize(e), (x) => binaryen.MemoryCopy.setSize(e, x));
			return;
		case binaryen.MemoryFillId:
			visit(binaryen.MemoryFill.getDest(e), (x) => binaryen.MemoryFill.setDest(e, x));
			visit(binaryen.MemoryFill.getValue(e), (x) => binaryen.MemoryFill.setValue(e, x));
			visit(binaryen.MemoryFill.getSize(e), (x) => binaryen.MemoryFill.setSize(e, x));
			return;
		case binaryen.MemoryInitId:
			visit(binaryen.MemoryInit.getDest(e), (x) => binaryen.MemoryInit.setDest(e, x));
			visit(binaryen.MemoryInit.getOffset(e), (x) => binaryen.MemoryInit.setOffset(e, x));
			visit(binaryen.MemoryInit.getSize(e), (x) => binaryen.MemoryInit.setSize(e, x));
			return;
		case binaryen.AtomicRMWId:
			visit(binaryen.AtomicRMW.getPtr(e), (x) => binaryen.AtomicRMW.setPtr(e, x));
			visit(binaryen.AtomicRMW.getValue(e), (x) => binaryen.AtomicRMW.setValue(e, x));
			return;
		case binaryen.AtomicCmpxchgId:
			visit(binaryen.AtomicCmpxchg.getPtr(e), (x) => binaryen.AtomicCmpxchg.setPtr(e, x));
			visit(binaryen.AtomicCmpxchg.getExpected(e), (x) =>
				binaryen.AtomicCmpxchg.setExpected(e, x)
			);
			visit(binaryen.AtomicCmpxchg.getReplacement(e), (x) =>
				binaryen.AtomicCmpxchg.setReplacement(e, x)
			);
			return;
		case binaryen.AtomicWaitId:
			visit(binaryen.AtomicWait.getPtr(e), (x) => binaryen.AtomicWait.setPtr(e, x));
			visit(binaryen.AtomicWait.getExpected(e), (x) => binaryen.AtomicWait.setExpected(e, x));
			visit(binaryen.AtomicWait.getTimeout(e), (x) => binaryen.AtomicWait.setTimeout(e, x));
			return;
		case binaryen.AtomicNotifyId:
			visit(binaryen.AtomicNotify.getPtr(e), (x) => binaryen.AtomicNotify.setPtr(e, x));
			visit(binaryen.AtomicNotify.getNotifyCount(e), (x) =>
				binaryen.AtomicNotify.setNotifyCount(e, x)
			);
			return;
		case binaryen.SIMDExtractId:
			visit(binaryen.SIMDExtract.getVec(e), (x) => binaryen.SIMDExtract.setVec(e, x));
			return;
		case binaryen.SIMDReplaceId:
			visit(binaryen.SIMDReplace.getVec(e), (x) => binaryen.SIMDReplace.setVec(e, x));
			visit(binaryen.SIMDReplace.getValue(e), (x) => binaryen.SIMDReplace.setValue(e, x));
			return;
		case binaryen.SIMDShuffleId:
			visit(binaryen.SIMDShuffle.getLeft(e), (x) => binaryen.SIMDShuffle.setLeft(e, x));
			visit(binaryen.SIMDShuffle.getRight(e), (x) => binaryen.SIMDShuffle.setRight(e, x));
			return;
		case binaryen.SIMDTernaryId:
			visit(binaryen.SIMDTernary.getA(e), (x) => binaryen.SIMDTernary.setA(e, x));
			visit(binaryen.SIMDTernary.getB(e), (x) => binaryen.SIMDTernary.setB(e, x));
			visit(binaryen.SIMDTernary.getC(e), (x) => binaryen.SIMDTernary.setC(e, x));
			return;
		case binaryen.SIMDShiftId:
			visit(binaryen.SIMDShift.getVec(e), (x) => binaryen.SIMDShift.setVec(e, x));
			visit(binaryen.SIMDShift.getShift(e), (x) => binaryen.SIMDShift.setShift(e, x));
			return;
		case binaryen.SIMDLoadId:
			visit(binaryen.SIMDLoad.getPtr(e), (x) => binaryen.SIMDLoad.setPtr(e, x));
			return;
		case binaryen.SIMDLoadStoreLaneId:
			visit(binaryen.SIMDLoadStoreLane.getPtr(e), (x) =>
				binaryen.SIMDLoadStoreLane.setPtr(e, x)
			);
			visit(binaryen.SIMDLoadStoreLane.getVec(e), (x) =>
				binaryen.SIMDLoadStoreLane.setVec(e, x)
			);
			return;
		default:
			if (leaves.has(id)) return;
			unknown.add(refused[id] ?? `expression kind ${id}`);
	}
}
