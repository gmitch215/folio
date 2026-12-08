import { expect, test } from 'vitest';
import { installGlueHooks, patchGlue } from '../../../../src/derived/swap/glue.ts';
import type { LogicalHeap } from '../../../../src/derived/swap/pager.ts';

const VIEWS = 'var cfwSafeSubarray=function(v){';
const TO_STRING =
	'var UTF8ToString=(ptr,maxBytesToRead)=>{ptr>>>=0;return ptr?UTF8ArrayToString(HEAPU8,ptr,maxBytesToRead):""};';
const FROM_STRING =
	'var stringToUTF8=(str,outPtr,maxBytesToWrite)=>stringToUTF8Array(str,HEAPU8,outPtr,maxBytesToWrite);';

test('patchGlue refuses glue whose anchors are missing or repeated', () => {
	expect(() => patchGlue('')).toThrow('glue anchor not found once');
	expect(() => patchGlue(VIEWS + TO_STRING)).toThrow('glue anchor not found once');
	expect(() => patchGlue(VIEWS + TO_STRING + FROM_STRING + VIEWS)).toThrow(
		'glue anchor not found once'
	);
});

test('patchGlue routes the heap views and the string helpers through the hooks', () => {
	const patched = patchGlue(`${VIEWS}${TO_STRING}${FROM_STRING}`);
	expect(patched).toContain('globalThis.__folioHeapHook');
	expect(patched).toContain('globalThis.__folioHeap');
	expect(patched).toContain('h.cstr(ptr,maxBytesToRead)');
	expect(patched).not.toContain(TO_STRING);
	expect(patched).not.toContain(FROM_STRING);
});

test('installGlueHooks maps a view constructor to the heap view and clears on undefined', () => {
	const marker = { id: 'HEAPU8 view' };
	const heap = { views: { HEAPU8: marker } } as unknown as LogicalHeap;
	const g = globalThis as Record<string, any>;
	installGlueHooks(heap);
	expect(g.__folioHeap).toBe(heap);
	expect(g.__folioHeapHook({ constructor: { name: 'Uint8Array' } })).toBe(marker);
	installGlueHooks(undefined);
	expect(g.__folioHeap).toBeUndefined();
	expect(g.__folioHeapHook).toBeUndefined();
});
