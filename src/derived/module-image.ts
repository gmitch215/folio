import { codecPageBytes, DerivedError } from './codec.ts';

/** The memory a module has right after instantiation, without running any code. */
export interface ModuleImage {
	/** Active data segments laid out from address 0 to the end of the last one. */
	image: Uint8Array;
	/** The memory's initial size in pages, 0 when the module declares no memory. */
	initialPages: number;
	/** Active data segments applied. */
	segments: number;
}

class Reader {
	readonly bytes: Uint8Array;
	at = 0;

	constructor(bytes: Uint8Array) {
		this.bytes = bytes;
	}

	u8(): number {
		if (this.at >= this.bytes.length) throw new DerivedError('module', 'module ends early');
		return this.bytes[this.at++]!;
	}

	u32(): number {
		let result = 0;
		let shift = 0;
		for (;;) {
			const b = this.u8();
			result += (b & 0x7f) * 2 ** shift;
			if ((b & 0x80) === 0) return result;
			shift += 7;
			if (shift > 35) throw new DerivedError('module', 'a LEB128 value is too long');
		}
	}

	s32(): number {
		let result = 0;
		let shift = 0;
		for (;;) {
			const b = this.u8();
			result |= (b & 0x7f) << shift;
			shift += 7;
			if ((b & 0x80) === 0) {
				if (shift < 32 && (b & 0x40) !== 0) result |= -1 << shift;
				return result | 0;
			}
			if (shift > 35) throw new DerivedError('module', 'a LEB128 value is too long');
		}
	}

	take(n: number): Uint8Array {
		if (this.at + n > this.bytes.length) throw new DerivedError('module', 'module ends early');
		const out = this.bytes.subarray(this.at, this.at + n);
		this.at += n;
		return out;
	}

	name(): string {
		return new TextDecoder().decode(this.take(this.u32()));
	}
}

function limits(r: Reader): number {
	const flags = r.u8();
	const min = r.u32();
	if (flags & 1) r.u32();
	return min;
}

function offsetOf(r: Reader): number {
	const op = r.u8();
	if (op !== 0x41)
		throw new DerivedError('module', `a data segment offset uses opcode 0x${op.toString(16)}`);
	const value = r.s32();
	if (r.u8() !== 0x0b) throw new DerivedError('module', 'a data segment offset is not constant');
	return value >>> 0;
}

/**
 * Reads a module's declared memory size and lays its active data segments out as the bytes linear
 * memory holds at instantiation. Segment offsets must be `i32.const`; an offset read from a global
 * or an extended constant expression throws `DerivedError` with code `module`. Passive segments
 * are not part of the image. A module that defines its memory must fit its segments in it; one that
 * imports its memory may declare a smaller minimum than its segments need (the host supplies the
 * real size, as after `lowerMemoryMinimum`), so that check is skipped. The result is the predictor
 * `module` that the checkpoint store and `encodeDerived` take.
 */
export function moduleImage(wasm: Uint8Array): ModuleImage {
	const r = new Reader(wasm);
	if (r.take(4).join() !== '0,97,115,109') throw new DerivedError('module', 'not a Wasm module');
	r.take(4);
	let initialPages = 0;
	let defined = false;
	const segments: [number, Uint8Array][] = [];
	while (r.at < wasm.length) {
		const id = r.u8();
		const size = r.u32();
		const end = r.at + size;
		if (id === 2) {
			const count = r.u32();
			for (let i = 0; i < count; i++) {
				r.name();
				r.name();
				const kind = r.u8();
				if (kind === 0) r.u32();
				else if (kind === 1) {
					r.u8();
					limits(r);
				} else if (kind === 2) initialPages = limits(r);
				else if (kind === 3) {
					r.u8();
					r.u8();
				} else if (kind === 4) {
					r.u8();
					r.u32();
				} else throw new DerivedError('module', `unknown import kind ${kind}`);
			}
		} else if (id === 5) {
			const count = r.u32();
			if (count > 0) {
				initialPages = limits(r);
				defined = true;
			}
		} else if (id === 11) {
			const count = r.u32();
			for (let i = 0; i < count; i++) {
				const flags = r.u32();
				if (flags === 1) {
					r.take(r.u32());
					continue;
				}
				if (flags === 2 && r.u32() !== 0)
					throw new DerivedError('module', 'a data segment names memory 1');
				if (flags > 2)
					throw new DerivedError('module', `unknown data segment flags ${flags}`);
				const at = offsetOf(r);
				segments.push([at, r.take(r.u32())]);
			}
		}
		r.at = end;
	}
	let length = 0;
	for (const [at, bytes] of segments) length = Math.max(length, at + bytes.length);
	if (defined && length > initialPages * 65536)
		throw new DerivedError('module', 'a data segment ends past the initial memory');
	const image = new Uint8Array(length);
	for (const [at, bytes] of segments) image.set(bytes, at);
	return { image, initialPages, segments: segments.length };
}

/**
 * The 4 KiB page of a module image at codec page `index`: a view when the image covers it, a padded
 * copy when it covers part of it, and undefined when the image ends before it.
 */
export function modulePageAt(image: Uint8Array | undefined, index: number): Uint8Array | undefined {
	if (!image) return undefined;
	const at = index * codecPageBytes;
	if (at + codecPageBytes <= image.length) return image.subarray(at, at + codecPageBytes);
	if (at >= image.length) return undefined;
	const page = new Uint8Array(codecPageBytes);
	page.set(image.subarray(at));
	return page;
}
