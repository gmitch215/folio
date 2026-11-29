import binaryen from 'binaryen';
import { expect, test } from 'vitest';
import {
	Pager,
	physicalPagesFor,
	type Layout,
	type PageStore
} from '../../../../scripts/research/elastic-pager.ts';
import { translate } from '../../../../scripts/research/elastic-translate.ts';

const SIZE = 4096;
// 4 KiB translation pages, a table over the first 1 GiB, identity pages below the table
const layout: Layout = {
	pageShift: 12,
	tableBits: 18,
	tableBase: 4 * 65536,
	identity: [[0, 64]],
	heapStart: 512,
	frameRuns: [[320, Infinity]]
};
const HEAP = 512 * SIZE;

class MapStore implements PageStore {
	pages = new Map<number, Uint8Array>();
	storedBytes = 0;
	read(page: number, into: Uint8Array) {
		into.set(this.pages.get(page)!);
	}
	write(page: number, bytes: Uint8Array) {
		expect(bytes.length).toBe(SIZE);
		this.pages.set(page, bytes.slice());
	}
}

function module() {
	const wat = `(module (import "env" "memory" (memory 20)) (global $sp (mut i32) (i32.const 65536))
		(func (export "put") (param i32 i64) (i64.store (local.get 0) (local.get 1)))
		(func (export "get") (param i32) (result i64) (i64.load (local.get 0)))
		(func (export "put32") (param i32 i32) (i32.store (local.get 0) (local.get 1)))
		(func (export "get32") (param i32) (result i32) (i32.load (local.get 0))))`;
	const mod = binaryen.parseText(wat);
	mod.setFeatures(binaryen.Features.MVP);
	const bytes = mod.emitBinary();
	mod.dispose();
	return translate(bytes, {
		tableBase: layout.tableBase,
		staticLimit: 0,
		stackFloor: 0,
		pageShift: 12,
		tableBits: 18
	}).bytes;
}

function run(frames: number) {
	const store = new MapStore();
	const memory = new WebAssembly.Memory({
		initial: Math.max(20, physicalPagesFor(layout, frames))
	});
	const pager = new Pager({ memory, layout, frames, store, logicalBytes: 700 * SIZE });
	const instance = new WebAssembly.Instance(new WebAssembly.Module(new Uint8Array(module())), {
		env: { memory },
		folio: { slow: pager.slow, stack_miss: pager.stackMiss }
	});
	return { ex: instance.exports as Record<string, (...a: any[]) => any>, pager, store };
}

test('the pager runs in 4 KiB pages and hands the store 4 KiB pages', () => {
	const { ex, pager, store } = run(3);
	expect(pager.pageBytes).toBe(SIZE);
	expect(pager.pageShift).toBe(12);
	for (let page = 0; page < 40; page++) ex.put32!(HEAP + page * SIZE + 8, page * 1000 + 1);
	for (let page = 0; page < 40; page++)
		expect(ex.get32!(HEAP + page * SIZE + 8)).toBe(page * 1000 + 1);
	expect(pager.stats.evictions).toBeGreaterThan(20);
	expect(store.pages.size).toBeGreaterThan(20);
});

test('three frames equal all frames on the same program', () => {
	const small = run(3);
	const big = run(80);
	for (const { ex } of [small, big]) {
		for (let page = 0; page < 60; page++) ex.put32!(HEAP + page * SIZE + 16, page * 7);
		ex.put32!(HEAP + 4, 9);
	}
	const sums = [small, big].map(({ ex }) => {
		let total = 0;
		for (let page = 0; page < 60; page++)
			total = (total + ex.get32!(HEAP + page * SIZE + 16)) | 0;
		return [total, ex.get32!(HEAP + 4)];
	});
	expect(sums[0]).toEqual(sums[1]);
	expect(small.pager.stats.evictions).toBeGreaterThan(20);
	expect(big.pager.stats.evictions).toBe(0);
});

test('an access across a 4 KiB boundary keeps both pages and their neighbours', () => {
	const { ex, pager } = run(4);
	for (let page = 3; page < 8; page++) ex.put32!(HEAP + page * SIZE + 8, page + 100);
	ex.put!(HEAP + 5 * SIZE - 4, 0x1122334455667788n);
	expect(ex.get!(HEAP + 5 * SIZE - 4)).toBe(0x1122334455667788n);
	expect(ex.get32!(HEAP + 5 * SIZE)).toBe(0x11223344);
	expect(pager.stats.straddles).toBeGreaterThanOrEqual(2);
	for (const page of [3, 4, 6, 7]) expect(ex.get32!(HEAP + page * SIZE + 8)).toBe(page + 100);
	expect(ex.get32!(HEAP + 5 * SIZE + 8)).toBe(105);
});
