import { memoryImports } from './imports.ts';

/** Where `importMemory` declares the memory import. */
export interface ImportMemoryOptions {
	/** Import module name, default `env`. */
	module?: string;
	/** Import field name, default `memory`. */
	name?: string;
}

interface Section {
	id: number;
	start: number;
	end: number;
}

const truncated = () => new RangeError('truncated wasm module');

function uleb(bytes: Uint8Array, at: number): [value: number, next: number] {
	let value = 0;
	for (let shift = 0; shift < 35; shift += 7) {
		if (at >= bytes.length) throw truncated();
		const part = bytes[at++]!;
		value += (part & 127) * 2 ** shift;
		if (!(part & 128)) return [value, at];
	}
	throw new RangeError('invalid wasm integer');
}

function encode(value: number): number[] {
	const out: number[] = [];
	do {
		const part = value % 128;
		value = Math.floor(value / 128);
		out.push(value ? part | 128 : part);
	} while (value);
	return out;
}

const text = (value: string): number[] => {
	const bytes = new TextEncoder().encode(value);
	return [...encode(bytes.length), ...bytes];
};

function sectionsOf(bytes: Uint8Array): Section[] {
	if (
		bytes.length < 8 ||
		bytes[0] !== 0x00 ||
		bytes[1] !== 0x61 ||
		bytes[2] !== 0x73 ||
		bytes[3] !== 0x6d
	)
		throw new TypeError('not a wasm module');
	const sections: Section[] = [];
	let at = 8;
	while (at < bytes.length) {
		const id = bytes[at++]!;
		const [length, start] = uleb(bytes, at);
		const end = start + length;
		if (end > bytes.length) throw truncated();
		sections.push({ id, start, end });
		at = end;
	}
	return sections;
}

/**
 * Moves a module's one defined memory to an imported memory, with the limits unchanged.
 *
 * A defined memory is created by `instantiate`, so the host cannot hand a new instance the memory of
 * one it dropped. After this change the host passes the memory in, which is what lets a
 * {@link MemoryPool} give a successor its predecessor's allocation. Nothing else in the module
 * moves: the memory index stays 0, a `memory` export re-exports the import, and active data
 * segments are written into whatever memory the host passes. The imported memory must have at
 * least the initial pages and at most the maximum that the module declared, and a shared memory
 * stays shared. A module that already imports its memory and defines none comes back as a copy.
 * Returns a new module and leaves `bytes` alone.
 * @throws TypeError when the bytes are not a module, or the module has no memory or more than one.
 * @throws RangeError when the module is truncated.
 */
export function importMemory(
	bytes: Uint8Array,
	options: ImportMemoryOptions = {}
): Uint8Array<ArrayBuffer> {
	const sections = sectionsOf(bytes);
	const defined = sections.find((section) => section.id === 5);
	if (!defined) {
		if (memoryImports(bytes).length > 0) return bytes.slice();
		throw new TypeError('the module defines no memory to import');
	}
	const [count, limitsAt] = uleb(bytes, defined.start);
	if (count !== 1) throw new TypeError(`expected one memory, found ${count}`);
	// a memory import is typed like a memory section entry: flags, minimum and optional maximum
	const entry = [
		...text(options.module ?? 'env'),
		...text(options.name ?? 'memory'),
		0x02,
		...bytes.subarray(limitsAt, defined.end)
	];
	const existing = sections.find((section) => section.id === 2);
	const parts: Uint8Array[] = [bytes.subarray(0, 8)];
	const put = (id: number, body: ArrayLike<number>) =>
		parts.push(Uint8Array.from([id, ...encode(body.length)]), Uint8Array.from(body));
	// import sits before every other non-custom section after the types
	const slot = existing
		? undefined
		: sections.find((section) => section.id > 2 && section.id !== 5);
	for (const section of sections) {
		if (section === slot) put(2, [1, ...entry]);
		if (section.id === 5) continue;
		if (section.id === 2) {
			const [imports, bodyAt] = uleb(bytes, section.start);
			put(2, [...encode(imports + 1), ...bytes.subarray(bodyAt, section.end), ...entry]);
			continue;
		}
		parts.push(
			Uint8Array.from([section.id, ...encode(section.end - section.start)]),
			bytes.subarray(section.start, section.end)
		);
	}
	if (!existing && !slot) put(2, [1, ...entry]);
	const out = new Uint8Array(parts.reduce((total, part) => total + part.length, 0));
	let at = 0;
	for (const part of parts) {
		out.set(part, at);
		at += part.length;
	}
	return out;
}
