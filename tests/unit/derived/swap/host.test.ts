import { expect, test } from 'vitest';
import {
	initTable,
	MISS_ENTRY,
	translationHost,
	TranslationMiss
} from '../../../../src/derived/swap/host.ts';

const PAGE = 65536;

// a table at byte 0 of an 8-page memory: entries 5 and 6 share delta 7, entry 7 has delta 9
function table(memory: WebAssembly.Memory) {
	const t = new Int32Array(memory.buffer, 0, 65536);
	t.fill(MISS_ENTRY);
	t[5] = 7;
	t[6] = 7;
	t[7] = 9;
	return t;
}

test('initTable maps the first pages and leaves the rest as misses', () => {
	const memory = new WebAssembly.Memory({ initial: 8 });
	initTable(memory, 0, 3);
	const t = new Int32Array(memory.buffer, 0, 65536);
	expect(t[0]).toBe(0);
	expect(t[2]).toBe(0);
	expect(t[3]).toBe(MISS_ENTRY);
});

test('a TranslationMiss names the address, the width and what failed', () => {
	const err = new TranslationMiss(0x12345, 4, 'page straddle');
	expect(err.name).toBe('TranslationMiss');
	expect(err.address).toBe(0x12345);
	expect(err.bytes).toBe(4);
	expect(err.message).toBe('folio.translate: page straddle at 0x00012345 (4 bytes)');
});

test('the host returns the delta of a mapped page and counts the call', () => {
	const memory = new WebAssembly.Memory({ initial: 8 });
	table(memory);
	const host = translationHost(memory, 0);
	const slow = host.imports.folio.slow!;
	expect(slow(5 * PAGE, 4, 4)).toBe(7);
	expect(host.counts.slow).toBe(1);
	expect(host.counts.straddles).toBe(0);
});

test('a straddle into a page with the same delta is served, another delta throws', () => {
	const memory = new WebAssembly.Memory({ initial: 8 });
	table(memory);
	const host = translationHost(memory, 0);
	const slow = host.imports.folio.slow!;
	expect(slow(6 * PAGE - 2, 0, 4)).toBe(7);
	expect(host.counts.straddles).toBe(1);
	expect(() => slow(7 * PAGE - 2, 0, 4)).toThrow(TranslationMiss);
	expect(() => slow(7 * PAGE - 2, 0, 4)).toThrow('page straddle');
});

test('a miss, an address past 32 bits and a stack-window violation throw typed errors', () => {
	const memory = new WebAssembly.Memory({ initial: 8 });
	table(memory);
	const host = translationHost(memory, 0);
	const slow = host.imports.folio.slow!;
	expect(() => slow(3 * PAGE, 0, 4)).toThrow('page miss');
	expect(() => slow(0xffffffff, 2, 4)).toThrow('address wrap');
	expect(() => host.imports.folio.stack_miss!(0x40)).toThrow('stack window');
});
