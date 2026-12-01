import type { GlobalValue } from './bake.ts';
import {
	CheckpointError,
	checkManifest,
	hashPages,
	runSlice,
	type CheckpointStore,
	type LoadOptions,
	type SaveOptions,
	type SliceCheckpoint,
	type SliceOptions
} from './continuation.ts';
import { pageBytes } from './pages.ts';

/**
 * Where a paged guest reads a logical page that it has not written since it attached. A restore
 * points it at the newest checkpoint, so the guest brings a page back from the checkpoint store the
 * first time it touches it and never loads the whole heap at once.
 */
export interface PageSource {
	/**
	 * Copies the committed content of logical `page` into `into` and returns true, or returns false
	 * when the page was never written and reads as zeros. Throws `CheckpointError` when a copy fails
	 * its hash.
	 */
	read(page: number, into: Uint8Array): boolean;
}

/**
 * A guest whose logical address space is larger than its `WebAssembly.Memory`. The memory holds the
 * identity pages (static data, the stack window), the page table and a fixed number of frames. A
 * pager keeps recently used heap pages in the frames and everything else in a store. This is the
 * contract a pager implements so that `runSlice` can checkpoint and restore it.
 *
 * A checkpoint of such a guest is its logical pages, not its physical memory. The manifest carries
 * one hash per logical page, from page 0 up to `logicalBytes`. The identity pages come from
 * `memory` and every other page from the pager. Frames and the page table are never saved: a
 * restored guest starts with empty frames and a table that holds the identity entries.
 */
export interface PagedGuest {
	/** The physical memory: identity pages, page table and frames. */
	readonly memory: WebAssembly.Memory;
	/**
	 * Logical pages that live in `memory` at their own index, as `[first, end)` ranges. Their bytes
	 * are checkpointed from `memory` and restored into it before the guest runs.
	 */
	readonly identityRanges: readonly (readonly [number, number])[];
	/** Size of the logical address space in use, a multiple of 64 KiB. The pager owns it. */
	logicalBytes: number;
	/**
	 * Writes every modified resident page to the pager's store, so that `readPage` returns its
	 * current bytes, and starts tracking modifications again. Pages stay resident. Cheap when
	 * nothing changed.
	 */
	flush(): void;
	/**
	 * Heap pages whose content changed since the last `mark`, in ascending order, counting pages the
	 * pager wrote back on its own before `flush`. Identity pages are not listed.
	 */
	written(): readonly number[];
	/** Forgets the pages `written` returned. Called once a checkpoint holding them has committed. */
	mark(): void;
	/** Copies the current bytes of a heap page, resident or stored, into `into` (64 KiB). */
	readPage(page: number, into: Uint8Array): void;
	/**
	 * Resets the pager to a fresh state over a restored checkpoint: every frame free, every heap
	 * page unmapped, `logicalBytes` set, and `base` consulted for a page the pager has not written
	 * since. Called after the identity pages are back in `memory` and before the guest runs.
	 */
	attach(base: PageSource, logicalBytes: number): void;
}

const zeroHash = hashPages(new Uint8Array(pageBytes));

function sameHash(hashes: Uint32Array, page: number, lo: number, hi: number) {
	return hashes[page * 2] === lo && hashes[page * 2 + 1] === hi;
}

function identityPages(guest: PagedGuest): number[] {
	const out: number[] = [];
	for (const [first, end] of guest.identityRanges)
		for (let page = first; page < end; page++) out.push(page);
	return out;
}

function assertWhole(guest: PagedGuest) {
	if (!Number.isInteger(guest.logicalBytes) || guest.logicalBytes % pageBytes)
		throw new RangeError(
			`logicalBytes must be a whole number of 64 KiB pages, got ${guest.logicalBytes}`
		);
}

/**
 * Commits the logical pages that changed since the last checkpoint. The changed pages are the
 * heap pages `guest.written()` lists plus the identity pages whose hash differs from the previous
 * manifest. A page that is all zeros is recorded in the manifest and stores no copy. The cost of a
 * commit follows the number of changed pages, not the size of the heap.
 *
 * Returns the committed epoch and what it wrote. If `store.commit` throws (the platform's CPU
 * signal can cut a commit), nothing is marked and the next call writes the same pages again.
 */
export function savePagedCheckpoint(
	store: CheckpointStore,
	guest: PagedGuest,
	options: SaveOptions = {}
): { epoch: number; pagesWritten: number; bytesWritten: number } {
	if (options.state !== undefined && options.stateJson !== undefined)
		throw new TypeError('pass state or stateJson, not both');
	assertWhole(guest);
	guest.flush();
	const previous = store.latest();
	const count = guest.logicalBytes / pageBytes;
	if (previous && previous.byteLength / pageBytes > count)
		throw new CheckpointError(
			'size',
			`logical space shrank from ${previous.byteLength} to ${guest.logicalBytes} bytes`
		);
	const hashes = new Uint32Array(count * 2);
	for (let page = 0; page < count; page++) {
		hashes[page * 2] = zeroHash[0]!;
		hashes[page * 2 + 1] = zeroHash[1]!;
	}
	if (previous) hashes.set(previous.hashes.subarray(0, previous.hashes.length));
	const pages = new Map<number, Uint8Array>();
	const scratch = new Uint8Array(pageBytes);
	const include = (page: number, bytes: Uint8Array) => {
		const [lo, hi] = hashPages(bytes);
		if (
			previous &&
			page < previous.hashes.length / 2 &&
			sameHash(previous.hashes, page, lo!, hi!)
		)
			return;
		hashes[page * 2] = lo!;
		hashes[page * 2 + 1] = hi!;
		// a zero page stores nothing; its hash in the manifest is what restores it
		if (lo === zeroHash[0] && hi === zeroHash[1]) return;
		pages.set(page, bytes.slice());
	};
	const physical = new Uint8Array(guest.memory.buffer);
	const identity = new Set(identityPages(guest));
	for (const page of identity) {
		if ((page + 1) * pageBytes > physical.length)
			throw new RangeError(`identity page ${page} is outside the memory`);
		include(page, physical.subarray(page * pageBytes, (page + 1) * pageBytes));
	}
	for (const page of guest.written()) {
		if (identity.has(page) || page >= count)
			throw new RangeError(`page ${page} is not a heap page of this guest`);
		guest.readPage(page, scratch);
		include(page, scratch);
	}
	const epoch = (previous?.epoch ?? 0) + 1;
	const globals: Record<string, GlobalValue> = {};
	for (const [name, global] of Object.entries(options.globals ?? {}))
		globals[name] = global.value as GlobalValue;
	store.commit(
		{
			epoch,
			byteLength: guest.logicalBytes,
			hashes,
			globals,
			state:
				options.state ??
				(options.stateJson === undefined ? undefined : JSON.stringify(options.stateJson)),
			...(options.identity ? { identity: { ...options.identity } } : {})
		},
		pages
	);
	guest.mark();
	return { epoch, pagesWritten: pages.size, bytesWritten: pages.size * pageBytes };
}

/**
 * Restores the newest paged checkpoint. Only the identity pages are copied into `guest.memory`
 * here, and each is verified against its hash first. Every other page stays in the store and is
 * read, and verified, the first time the guest touches it. Mutable globals are written back as
 * `loadCheckpoint` does. Returns undefined when the store is empty.
 */
export function loadPagedCheckpoint(
	store: CheckpointStore,
	guest: PagedGuest,
	options: Pick<LoadOptions, 'globals' | 'identity' | 'expectEpoch'> = {}
): { epoch: number; state?: string; json<T>(): T } | undefined {
	const manifest = store.latest();
	if (!manifest) return undefined;
	checkManifest(manifest, options);
	if (manifest.byteLength % pageBytes)
		throw new CheckpointError(
			'manifest',
			`byte length ${manifest.byteLength} is not whole pages`
		);
	const count = manifest.byteLength / pageBytes;
	if (manifest.hashes.length !== count * 2)
		throw new CheckpointError(
			'manifest',
			`${manifest.hashes.length} hash words for ${count} pages`
		);
	const globals = options.globals ?? {};
	const wanted = Object.keys(globals);
	const unmatched = [
		...wanted.filter((n) => !(n in manifest.globals)),
		...Object.keys(manifest.globals).filter((n) => !(n in globals))
	];
	if (unmatched.length)
		throw new CheckpointError('global', `globals differ: ${unmatched.join(', ')}`);

	const physical = new Uint8Array(guest.memory.buffer);
	const identity = identityPages(guest);
	const wantedPages = identity.filter((page) => page < count);
	const copies = store.pages(manifest.epoch, wantedPages);
	for (const page of wantedPages) {
		const bytes = pageOf(copies.get(page), manifest.hashes, page, manifest.epoch);
		physical.set(bytes, page * pageBytes);
	}
	for (const name of wanted) {
		try {
			globals[name]!.value = manifest.globals[name];
		} catch {
			throw new CheckpointError(
				'global',
				`global ${name} cannot take ${typeof manifest.globals[name]}`
			);
		}
	}
	const { epoch, state, hashes } = manifest;
	guest.attach(
		{
			read(page, into) {
				if (page >= count || sameHash(hashes, page, zeroHash[0]!, zeroHash[1]!))
					return false;
				into.set(pageOf(store.pages(epoch, [page]).get(page), hashes, page, epoch));
				return true;
			}
		},
		manifest.byteLength
	);
	return {
		epoch,
		state,
		json<T>(): T {
			return (state === undefined ? undefined : JSON.parse(state)) as T;
		}
	};
}

// a page whose manifest hash is the zero hash reads as zeros whatever older copy the store holds
function pageOf(
	copy: Uint8Array | undefined,
	hashes: Uint32Array,
	page: number,
	epoch: number
): Uint8Array {
	if (sameHash(hashes, page, zeroHash[0]!, zeroHash[1]!)) return new Uint8Array(pageBytes);
	if (!copy) throw new CheckpointError('manifest', `page ${page} has no copy at epoch ${epoch}`);
	if (copy.length !== pageBytes)
		throw new CheckpointError('manifest', `page ${page} copy is ${copy.length} bytes`);
	const [lo, hi] = hashPages(copy);
	if (!sameHash(hashes, page, lo!, hi!))
		throw new CheckpointError('hash', `page ${page} fails its hash at epoch ${epoch}`);
	return copy;
}

/**
 * The `checkpoint` option of `runSlice` for a paged guest: `savePagedCheckpoint` for the commit and
 * `loadPagedCheckpoint` for the restore.
 */
export function pagedCheckpoint(guest: PagedGuest): SliceCheckpoint {
	return {
		save: (store, options) => savePagedCheckpoint(store, guest, options),
		load: (store, options) => loadPagedCheckpoint(store, guest, options)
	};
}

/** Options for `runPagedSlice`: those of `runSlice`, with the paged guest in place of the memory. */
export type PagedSliceOptions = Omit<SliceOptions, 'memory' | 'checkpoint'> & {
	guest: PagedGuest;
};

/**
 * `runSlice` for a paged guest. Each event restores the last checkpoint if the isolate changed,
 * runs the guest to its budget or signal, and commits only the logical pages that changed. The
 * pager's own spill between commits is scratch: a kill discards it with the rest of the work since
 * the last commit, and a restore reads pages back from the checkpoint store on demand. Everything
 * else (budget doubling, attempt rows, loss detection, signal stops) is `runSlice`.
 */
export function runPagedSlice(options: PagedSliceOptions) {
	const { guest, ...rest } = options;
	return runSlice({ ...rest, memory: guest.memory, checkpoint: pagedCheckpoint(guest) });
}
