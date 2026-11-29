import { createHash } from 'node:crypto';
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { translate } from './elastic-translate.ts';
import { binaryen } from './elastic-walk.ts';

// translates the shipped interpreter with a chosen page size and writes the module and its layout
// node derived-pager-build.ts OUTDIR SHIFT SHAPE   (SHIFT 12 or 16, SHAPE dirty or call)

const WASM_PAGE = 65536;
const MIB = 1048576;
const MEMORY_IMPORT = [3, 101, 110, 118, 6, 109, 101, 109, 111, 114, 121, 2, 1];
const worker = process.env.DRUPFLARE_WORKER ?? '/Users/gamer/gmitch215/drupflare/worker';

function readUleb(bytes: Uint8Array, at: number): number {
	let value = 0;
	let shift = 0;
	for (let i = at; ; i++) {
		value |= (bytes[i]! & 0x7f) << shift;
		shift += 7;
		if (!(bytes[i]! & 0x80)) return value;
	}
}

// the declared minimum is a two byte LEB in this build, so no offset moves
function patchInitialPages(out: Uint8Array, pages: number): number {
	const buffer = Buffer.from(out.buffer, out.byteOffset, out.byteLength);
	const at = buffer.indexOf(Buffer.from(MEMORY_IMPORT));
	if (at < 0 || buffer.indexOf(Buffer.from(MEMORY_IMPORT), at + 1) >= 0)
		throw new Error('the memory import is not unique');
	const start = at + MEMORY_IMPORT.length;
	let end = start;
	while (out[end]! & 0x80) end++;
	const declared = readUleb(out, start);
	if (end - start !== 1 || pages >= 1 << 14) throw new Error('unexpected memory limits');
	out[start] = (pages & 127) | 128;
	out[start + 1] = pages >> 7;
	return declared;
}

export function build(outDir: string, shift: number, shape: 'dirty' | 'call') {
	const input = readFileSync(join(worker, '.interp/php8.5.tuned.wasm'));
	const probe = binaryen.readBinary(new Uint8Array(input));
	const top = binaryen.Const.getValueI32(
		binaryen.getGlobalInfo(probe.getGlobalByIndex(0)).init
	) as number;
	probe.dispose();
	// the page table covers 1 GiB at 4 KiB pages (262,144 entries); the pager refuses beyond its cap
	const tableBits = shift === 16 ? 16 : 18;
	const tableBytes = (1 << tableBits) * 4;
	const stackEnd = top - 8 * MIB;
	const tableBase = Math.ceil(stackEnd / WASM_PAGE) * WASM_PAGE;
	const common = { exempt: true, tableBase, staticLimit: stackEnd, stackFloor: top - MIB };
	const options =
		shape === 'call'
			? { ...common, shape: 'call' as const, pageShift: shift, tableBits }
			: {
					...common,
					shape: 'inline' as const,
					dirty: true,
					writeTableBase: tableBase + tableBytes,
					pageShift: shift,
					tableBits
				};
	const began = performance.now();
	const result = translate(new Uint8Array(input), options);
	const ms = performance.now() - began;
	const out = Uint8Array.from(result.bytes);
	const tablesEnd = tableBase + tableBytes * (shape === 'dirty' ? 2 : 1);
	const tablesPage = tablesEnd / WASM_PAGE;
	const windowPage = Math.floor((top - MIB) / WASM_PAGE);
	const heapStart = Math.ceil(top / WASM_PAGE);
	const declaredPages = patchInitialPages(out, tablesPage + 1);
	if (!WebAssembly.validate(out)) throw new Error('the translated module is not valid');
	// the layout is in 64 KiB pages above; the pager reads it in translation pages
	const scale = 1 << (16 - shift);
	const sha = (b: Uint8Array) => createHash('sha256').update(b).digest('hex');
	const name = `php8.5.elastic-${shape}${shift === 16 ? '' : shift}`;
	const layout = {
		arm: shape,
		pageShift: shift,
		tableBits,
		tableBase,
		...(shape === 'dirty' ? { writeTableBase: tableBase + tableBytes } : {}),
		identity: [
			[0, tablesPage * scale],
			[windowPage * scale, heapStart * scale]
		],
		heapStart: heapStart * scale,
		frameRuns: [
			[tablesPage * scale, windowPage * scale],
			[heapStart * scale, null]
		],
		declaredPages,
		sourceSha256: sha(input),
		moduleSha256: sha(out),
		sourceBytes: input.length,
		moduleBytes: out.length,
		stats: result.stats,
		buildMs: Math.round(ms)
	};
	mkdirSync(outDir, { recursive: true });
	writeFileSync(join(outDir, `${name}.wasm`), out);
	writeFileSync(join(outDir, `${name}.json`), JSON.stringify(layout, null, '\t'));
	return { name, bytes: out.length, tableBase, tablesPage, heapStart, buildMs: layout.buildMs };
}

if (import.meta.main) {
	const [outDir, shift, shape] = process.argv.slice(2);
	if (!outDir || !shift || (shape !== 'dirty' && shape !== 'call'))
		throw new Error('usage: derived-pager-build.ts OUTDIR SHIFT dirty|call');
	console.log(JSON.stringify(build(outDir, Number(shift), shape)));
}
