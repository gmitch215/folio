const PAGE_BYTES = 65536;

/** A reference to a memory that the collector may clear. */
export interface WeakMemory {
	deref(): WebAssembly.Memory | undefined;
}

/** Options for a {@link MemoryPool}. */
export interface MemoryPoolOptions {
	/** @internal Builds the reference to a kept memory; tests pass one they can clear. */
	weak?: (memory: WebAssembly.Memory) => WeakMemory;
}

/** Options for {@link MemoryPool.claim}. */
export interface ClaimOptions {
	/** Fill a reused memory with zeros before it is returned. Default true. */
	zero?: boolean;
	/**
	 * Take a kept memory that is larger than the descriptor's initial size. Default true. Pass false
	 * when the guest treats everything past its start size as free space, so a larger memory would
	 * change what it sees.
	 */
	acceptLarger?: boolean;
}

/** A memory handed out by {@link MemoryPool.claim}. */
export interface MemoryClaim {
	/** The memory to instantiate into. */
	memory: WebAssembly.Memory;
	/** True when this is a kept memory and not a new allocation. */
	reused: boolean;
	/** Size in bytes when the claim returned, after any growth to the initial size. */
	startBytes: number;
	/**
	 * Bytes the memory has grown since `sinceBytes`, default the size at the claim. A reused memory
	 * starts large and keeps the largest size it ever reached, so a guard on absolute size reads a
	 * reused memory as grown. Measure growth from the boot size instead.
	 */
	grown(sinceBytes?: number): number;
}

interface Entry {
	ref: WeakMemory;
	limits?: WebAssembly.MemoryDescriptor;
	shared: boolean;
}

/**
 * A weak pool of dropped `WebAssembly.Memory` objects, keyed by name.
 *
 * V8 frees a memory only when a full collection runs, and nothing a Worker or Durable Object does
 * forces one. A guest that is dropped and replaced in the same isolate leaves the old memory
 * charged to the isolate while the new guest allocates its own, so for a while both count. The
 * pool keeps a weak reference to the old memory and gives it to the successor, which zeroes or
 * overwrites it and instantiates into it. The isolate holds one allocation where it held two. It
 * does not make a memory smaller: reuse avoids two overlapping allocations.
 *
 * Create one at module scope, because module scope lives as long as the isolate. Use a fixed key
 * for a single spare slot, or an object id when one isolate hosts several guests. The module must
 * import its memory so the host can pass one in; {@link importMemory} turns a defined memory into an
 * import.
 *
 * The references are weak, so a memory the collector already took is gone and `claim` allocates a
 * new one. Nothing may run in a kept memory after it is kept: once a successor claims it, a
 * predecessor that still runs would write into the successor's state.
 */
export class MemoryPool {
	readonly #entries = new Map<string, Entry>();
	readonly #created = new WeakMap<WebAssembly.Memory, WebAssembly.MemoryDescriptor>();
	readonly #weak: (memory: WebAssembly.Memory) => WeakMemory;

	constructor(options: MemoryPoolOptions = {}) {
		this.#weak = options.weak ?? ((memory) => new WeakRef(memory));
	}

	/**
	 * Keeps `memory` for the next `claim` of `key`, replacing what the key held. `limits` are the
	 * limits the memory was created with, so a claim with other limits declines it; a memory that
	 * `claim` created needs none.
	 */
	keep(key: string, memory: WebAssembly.Memory, limits?: WebAssembly.MemoryDescriptor): void {
		for (const [name, entry] of this.#entries) {
			if (!entry.ref.deref()) this.#entries.delete(name);
		}
		this.#entries.set(key, {
			ref: this.#weak(memory),
			limits: limits ?? this.#created.get(memory),
			shared: memory.buffer instanceof SharedArrayBuffer
		});
	}

	/**
	 * Returns the memory kept under `key` when it fits `descriptor`, otherwise a new memory.
	 *
	 * A kept memory fits when the collector has not taken it, its shared flag and (when known) its
	 * maximum match, and it is not larger than the descriptor's initial size unless `acceptLarger`
	 * allows it. A smaller kept memory grows to the initial size. A reused memory is zeroed unless
	 * `zero` is false, for a caller that restores an image over all of it. A memory that does not fit
	 * stays kept under its key.
	 */
	claim(
		key: string,
		descriptor: WebAssembly.MemoryDescriptor,
		options: ClaimOptions = {}
	): MemoryClaim {
		const taken = this.take(key, descriptor, options);
		if (taken) return taken;
		const memory = new WebAssembly.Memory(descriptor);
		this.#created.set(memory, { ...descriptor });
		return this.#claimed(memory, false);
	}

	/**
	 * Like {@link claim}, but returns undefined when nothing kept fits instead of allocating a new
	 * memory, so a caller can check first and choose what to do when the pool is empty. The options
	 * are the same. A restore that overwrites every page passes `zero: false` to skip the fill, and
	 * `acceptLarger: false` so it only takes a memory no larger than the start size.
	 */
	take(
		key: string,
		descriptor: WebAssembly.MemoryDescriptor,
		options: ClaimOptions = {}
	): MemoryClaim | undefined {
		const entry = this.#entries.get(key);
		const kept = entry?.ref.deref();
		if (entry && !kept) this.#entries.delete(key);
		if (!entry || !kept || !this.#fits(entry, kept, descriptor, options.acceptLarger ?? true))
			return undefined;
		this.#entries.delete(key);
		const pages = kept.buffer.byteLength / PAGE_BYTES;
		if (pages < descriptor.initial) kept.grow(descriptor.initial - pages);
		if (options.zero ?? true) new Uint8Array(kept.buffer).fill(0);
		return this.#claimed(kept, true);
	}

	/** Drops the memory kept under `key`, if any. */
	forget(key: string): void {
		this.#entries.delete(key);
	}

	/** The size in bytes of the memory kept under `key`, or 0 when nothing live is kept. */
	bytes(key: string): number {
		return this.#entries.get(key)?.ref.deref()?.buffer.byteLength ?? 0;
	}

	/** How many kept memories the collector has not taken, and their sizes added together. */
	residency(): { memories: number; bytes: number } {
		let memories = 0;
		let bytes = 0;
		for (const [key, entry] of this.#entries) {
			const memory = entry.ref.deref();
			if (!memory) {
				this.#entries.delete(key);
				continue;
			}
			memories++;
			bytes += memory.buffer.byteLength;
		}
		return { memories, bytes };
	}

	#fits(
		entry: Entry,
		kept: WebAssembly.Memory,
		descriptor: WebAssembly.MemoryDescriptor,
		acceptLarger: boolean
	): boolean {
		if (entry.shared !== Boolean(descriptor.shared)) return false;
		if (entry.limits && entry.limits.maximum !== descriptor.maximum) return false;
		if (!acceptLarger && kept.buffer.byteLength > descriptor.initial * PAGE_BYTES) return false;
		return true;
	}

	#claimed(memory: WebAssembly.Memory, reused: boolean): MemoryClaim {
		const startBytes = memory.buffer.byteLength;
		return {
			memory,
			reused,
			startBytes,
			grown: (sinceBytes = startBytes) => memory.buffer.byteLength - sinceBytes
		};
	}
}
