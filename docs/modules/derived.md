# Derived

## Overview

`@gmitch215/folio/derived` stores Wasm linear memory as derivations instead of bytes. A 4 KiB page that is zero, equal to the module's instantiate image, close to the same page in an earlier version, a word-delta series or compressible text is kept as the smallest frame that rebuilds it exactly. The codec is the one the derived-memory engine priced in its study, compiled from the same C source, so a page costs the bytes the study counted.

Four parts sit on the codec.

- Checkpoints. `sqlDerivedCheckpointStore` is a `CheckpointStore` for `saveCheckpoint` and `loadCheckpoint` from [Continuation](continuation.md). It writes each changed 64 KiB page as a delta against its previous version and rewrites a group as a keyframe row after `maxChain` deltas.
- Holders. `derivedHolder` keeps the cold chunks of an `ElasticRegion` encoded in memory, so a region's resident frames hold the touched chunks and the rest stays small.
- Extent restore. `planExtent` and `applyExtent` restore a dlmalloc heap into a smaller memory than it ran in, and `lowerMemoryMinimum` lowers the module's declared minimum so the smaller memory is legal.
- Pricing. `priceChain` and `scripts/research/derived.ts price` measure what a chain of your own memory images would cost before you adopt any of this.

What it does not do: it does not page a running guest's heap behind the guest's back. A guest's loads and stores reach linear memory directly, and nothing traps when a page is missing, so a page that is not at its address cannot be read. Derived memory applies to state the host owns: checkpoints, regions the host reads through a call, and the pages a restore creates. The [study](../studies/derived-memory.md) records which transparent designs it measured and rejected.

## Getting Started

Price a chain first. The script reads raw memory images in order, each against the one before it, and prints ratios of raw bytes over coded bytes for four checkpoint strategies.

```sh
node scripts/research/derived.ts price --module php.wasm boot.mem request-1.mem request-2.mem
```

Then keep the checkpoints in a Durable Object. The codec compiles Wasm from bytes, which Workers allow at module scope and refuse inside a request, so make the codec at the top of the file.

```ts no-check
import { createPageCodec, moduleImage, sqlDerivedCheckpointStore } from '@gmitch215/folio/derived';
import { loadCheckpoint, saveCheckpoint } from '@gmitch215/folio/continuation';
import { DurableObject } from 'cloudflare:workers';
import guest from './guest.wasm';

const codec = createPageCodec();

export class Job extends DurableObject {
  #memory = new WebAssembly.Memory({ initial: 16, maximum: 64 });

  override async fetch(): Promise<Response> {
    const store = sqlDerivedCheckpointStore(this.ctx.storage.sql, {
      codec,
      module: moduleImage(new Uint8Array(guest)).image,
      sync: () => this.ctx.storage.sync()
    });
    if (store.latest()) loadCheckpoint(store, this.#memory);
    // run the guest, then commit what changed
    saveCheckpoint(store, this.#memory);
    return Response.json(store.stats());
  }
}
```

The same store in Node, over a memory store, with a guest-free example that fits a test:

```ts
import { loadCheckpoint, saveCheckpoint } from '@gmitch215/folio/continuation';
import { memoryDerivedCheckpointStore } from '@gmitch215/folio/derived';

const memory = new WebAssembly.Memory({ initial: 4, maximum: 16 });
const store = memoryDerivedCheckpointStore({ maxChain: 4 });

saveCheckpoint(store, memory);
new Uint8Array(memory.buffer)[100] = 7;
saveCheckpoint(store, memory);

const restored = new WebAssembly.Memory({ initial: 1, maximum: 16 });
loadCheckpoint(store, restored);
console.log(new Uint8Array(restored.buffer)[100], store.stats().commits);
```

## Intermediate

### The Page Codec

`createPageCodec()` returns an encoder and decoder for 4 KiB pages. `encode(page, context)` returns the smallest frame among the members the context allows. The first byte of a frame names its member.

| member       | what it stores                                                                                           | needs                                                       |
| ------------ | -------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------- |
| `zero`       | nothing                                                                                                  | none                                                        |
| `const`      | one byte                                                                                                 | none                                                        |
| `module`     | the bytes that differ from the module image's page                                                       | `context.module`                                            |
| `temporal`   | the bytes that differ from the same page in the previous version                                         | `context.parent`                                            |
| `w32`, `w64` | Rice-coded differences between neighboring 32-bit or 64-bit words                                        | none                                                        |
| `zstd`       | the page compressed with zstd level 1                                                                    | none                                                        |
| `raw`        | the page, with a 4-byte header                                                                           | none                                                        |
| `xr`         | the bytes that differ from a reference, coded by position and value                                      | `module`, `parent`, or none (a constant)                    |
| `wr`         | word residuals against a lagged predictor, with an optional base                                         | none, `module`, or `parent`                                 |
| `zref`       | the page compressed with zstd, using the parent or module page as a prefix                               | `parent` or `module`                                        |
| `dm`         | up to 32 copies of runs from other offsets of the parent or module page, plus the bytes the copies leave | `parent` or `module`, as its copies and leftovers name them |
| `shuffle`    | the page's bytes regrouped by position within each word, then zstd                                       | none                                                        |

`encode(page, context, { objective })` chooses among these. The default, `fast`, takes the v1 members and `xr` against the parent or module. `bytes` takes the smallest frame among every member, at about 30 times the encode time, and a store or holder opts into it with its own `objective` option. `v1` takes the v1 catalog alone. An `xr` frame holds at most 512 exceptions, because decoding a larger one passes 20 µs at p99. The decoder accepts any valid frame up to a whole page. Only `bytes` emits `dm`. Its copies are exact, so one changed byte inside a moved run splits the copy in two; it wins on clean moves and rotations, and `zref` wins once a page has more than about 16 of them. The encoder builds a small index over the parent and module pages for each page and frees it before returning, so it holds no memory between calls.

`module` and `temporal` compete only when the caller supplies the page they refer to, and a frame that used one cannot decode without it: `decode` throws `DerivedError` with code `context`. Every other refusal is a `DerivedError` too, with `frame`, `size`, `codec`, `module` or `extent` as its code, so a damaged frame is distinguishable from a wrong call.

`createPageDecoder()` is the decode-only form. Its module is 71,423 bytes of Wasm built with Homebrew clang 23.1; the encoder module is 392,281 bytes, because it carries zstd's compressors for levels 1 to 12. A reader pays for the decoder and a writer for both. `compileDecoder()` and `compileCodec()` return the compiled `WebAssembly.Module`s, and `createPageCodec(module)` takes one you imported with a bundler. Compile at module scope on Workers.

Workerd refuses `new WebAssembly.Module(bytes)` at run time, which is what the embedded bytes need, so the Workers path imports the module instead. The package exports the encoder module as `@gmitch215/folio/derived/codec.wasm`, the same bytes the entry embeds. Wrangler turns a `.wasm` import into a compiled `WebAssembly.Module`, and `createPageCodec(module)` instantiates it with no compile step.

```ts no-check
import { derivedStore } from '@gmitch215/folio/derived';
import codecModule from '@gmitch215/folio/derived/codec.wasm';

export const openStore = (sql: SqlStorage) => derivedStore(sql, { codecModule });
```

`derivedStore(sql, { codecModule, ...options })` opens `sqlDerivedCheckpointStore` over a codec that `derivedCodec(codecModule)` makes once per compiled module and shares afterwards, so a store opened on every request instantiates no second codec. The option is named `codecModule` because `module` already means the guest's instantiate image. Without `codecModule` it uses the embedded codec, which compiles on first use, and an explicit `codec` option wins. `createPageCodec(module)` stays available for a codec you want to own.

`bun run build` writes the file to `dist/derived/codec.wasm` from the embedded base64, so it needs no compiler.

### Blocks

`encodeDerived(codec, page, context)` codes one 64 KiB Wasm page, the unit `saveCheckpoint` hands a store, as a block of sixteen frames. A block is one of six kinds. `zero` is one byte. `delta` stores a frame only for each 4 KiB page that changed against `context.parent` and a zero length for the rest, so an unchanged page costs 2 bytes. `key` codes every page alone, against `context.module` when given. `zstd` compresses the whole 64 KiB with zstd, which sees repeats across the sixteen pages that per-page frames cannot. `xor` compresses the page XORed with its parent, which beats the per-page delta when many bytes change a little. `raw` is the page. The encoder takes the smaller of delta and key, tries `zstd` and `xor` when that is over one sixteenth of a page, and falls back to raw when nothing beats the page. `context.zstdLevel` sets the level, 1 to 12, default 6; 0 turns the whole-block candidate off. `decodeDerived(decoder, block, context)` reverses it and needs the same parent and module image. A fourth argument, a 64 KiB buffer, makes it write the page there and return that buffer, so a caller that holds a frame decodes with no temporary array and no copy; `derivedHolder` reads this way.

### Checkpoint Stores

`sqlDerivedCheckpointStore(sql, options)` and `memoryDerivedCheckpointStore(options)` satisfy the `CheckpointStore` contract, so `saveCheckpoint`, `loadCheckpoint` and `runSlice` take them unchanged.

Rows are per group of `groupPages` Wasm pages, 16 by default, in the table `${prefix}rows`. A commit writes one row for each group that changed. A row that follows an earlier one holds only the changed pages as delta blocks. When a group already holds `maxChain` delta rows, which is 8 by default, the next commit rewrites the whole group as a keyframe row and deletes the older rows. That bounds the rows a restore reads for one page to `maxChain + 1`, and it bounds the bytes a store keeps beyond the latest state.

A commit may leave pages out. `savePagedCheckpoint` does for zero pages, recording only their zero hash in the manifest. The store writes such a page as a zero block when it rewrites the group as a keyframe, and only when the manifest hash for the page is the zero hash; a page with no block and any other hash makes the commit throw `CheckpointError` with code `manifest`. Reads (`pages`, `readPages`) return no copy for a page with no block, and the loader decides: `loadPagedCheckpoint` reads it as zero by its hash, and `loadCheckpoint` refuses it as it does for any store that lacks a page.

The commit order is the one `sqlCheckpointStore` uses: group rows, then the manifest, then pruning. A commit killed at any point leaves the previous manifest whole, and the next commit removes rows newer than it.

| option             | default           | what it does                                                                                                                                                                                             |
| ------------------ | ----------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `module`           | none              | The instantiate image. Pages the program has not written cost almost nothing. Read it with `moduleImage(wasm)`.                                                                                          |
| `maxChain`         | 8                 | Delta rows a group keeps before a keyframe rewrite.                                                                                                                                                      |
| `maxBloat`         | 0.25              | Delta bytes a group may hold, as a multiple of its keyframe row, before the next commit rewrites it. It bounds what the store holds beyond the latest state. `Infinity` leaves compaction to `maxChain`. |
| `groupPages`       | 16                | Wasm pages per row. Keep one value per prefix.                                                                                                                                                           |
| `zstdLevel`        | 6                 | zstd level of the whole-block candidate, 1 to 12. 0 turns it off. Level 6 stored a 65 MiB Thunder image in 16.4 MB against 18.0 MB at level 1, and 21.9 MB without the candidate.                        |
| `cacheBytes`       | 0                 | Bytes of recent pages kept in memory as parents, which saves decoding the previous version at commit.                                                                                                    |
| `codec`, `decoder` | made on first use | Share one codec across stores, or pass a decoder for a store that only reads.                                                                                                                            |
| `sync`             | none              | SQL only. Becomes the store's `flush`. Pass `() => storage.sync()` in a Durable Object.                                                                                                                  |

`store.stats()` returns commits, rows written and deleted, compactions, bytes of block data written and cache hits. Rows written matter on Durable Objects, where storage is billed per row.

### Module Images

`moduleImage(wasm)` reads the declared memory size and lays the active data segments out as the bytes memory holds at instantiation. A segment offset must be an `i32.const`; an offset read from a global throws `DerivedError` with code `module`. Passive segments are left out, so a module that applies its data with `memory.init` at startup, such as a kernel image, has an empty image. The store takes any bytes as its `module`, so pass the memory a boot image captured, or the first checkpoint, when the data segments are passive. The image can be any length; pages past its end have no module predictor.

### Holders

`derivedHolder(codec, { module, mode, zstdLevel })` is a `SyncHolder`, so `new ElasticRegion({ ..., holder })` keeps its cold chunks encoded in memory. A chunk of 64 KiB or more is held as blocks, in one of three modes. `zstd`, the default for a full codec, stores each 64 KiB as one zstd frame at `zstdLevel`, 1 by default, and is the cheapest to write. `derived` takes the smaller of per-page frames and the zstd frame, at more CPU. `pages` stores each 4 KiB page as its own frame. A chunk under 64 KiB always uses `pages`. A zero page costs 2 bytes in `pages` and a zero 64 KiB block one byte, and a chunk that is all zero costs nothing. `holder.stats()` reports chunks, stored bytes, pages encoded and decoded and the time spent in each. A holder keeps no earlier versions, so pages are coded alone, against the module image when one is given.

On a replayed PHP request trace, per-page frames stored more and cost more CPU than zstd on whole 64 KiB chunks, which is why `zstd` is the default; the [study](../studies/derived-memory.md) has the table.

### Extent Restore

A guest's memory grows and never shrinks, so a restored guest normally gets the memory size the snapshot had. For an Emscripten guest on dlmalloc, the top chunk ends at the highest live allocation and everything above it is free. `planExtent(memory, facts)` reads the allocator state and returns the smallest page count that keeps static data, the stack, `malloc_state` and the top chunk with its fencepost, and the words to rewrite so the allocator believes the smaller size: the top chunk's size and header, the segment size, the footprint and the fencepost. `applyExtent(memory, plan)` returns the image to copy into a memory of `plan.targetPages` pages. Pass the whole live memory to both, not the bytes up to `brk`: the target can lie above the break, and a view that is not a whole number of 64 KiB pages throws `DerivedError` with code `extent`.

`facts` describes where dlmalloc keeps its state in this build: `mstate` and the offsets of `top`, `topsize` and `seg`, the heap base, `brk`, the end of data and the stack, and optionally the address of the `sbrk` word. They are facts of the build, which an instrumented build can export. `planExtent` checks seven relations among them and the memory and throws `DerivedError` with code `extent` when any fails, because restoring at a size the heap does not believe would let `malloc` carve past the end of memory.

The restored memory must be legal for the module. A module that imports its memory with a minimum of 1,024 pages cannot be given a smaller one, so `lowerMemoryMinimum(wasm, pages)` rewrites that minimum in place, keeping the field's byte width. See the [study](../studies/derived-memory.md) for what a smaller restore saved and which requests it matched.

### Pricing Your Workload

`priceChain(images, { module })` and `priceImage` return the bytes a chain costs coded alone and against the previous image, the members chosen, and the unchanged and zero page counts. `node scripts/research/derived.ts price` wraps it with the baselines a checkpoint would otherwise use: changed 4 KiB pages stored whole, and the same compressed with zstd level 1. Ratios are raw bytes over coded bytes. Each coded page counts its frame plus a 2-byte length.

## Swap

Derived memory also runs as swap, a slow overflow tier for a program whose heap passes its memory limit. `@gmitch215/folio/swap` exports the same bindings under that name. It is not a speed feature, and its costs are measured in the [Swap](swap.md) page.

## Limits

- The catalog has no match member. The engine's catalog included a predictor that finds a page's bytes at another offset in the parent; the library omits it until the study of imported chains shows it is worth its cost.
- A transparent heap tier is out. The study measured per-access translation and a direct-read design, and neither met its registered rule.
- Extent restore is specific to dlmalloc 2.8 as built into the Emscripten module the study used, and it needs the build's layout facts and a module whose declared minimum allows the smaller memory.
- Called with no argument, the codec compiles Wasm from bytes, so on Workers the first `createPageCodec()` or `createPageDecoder()` call must run at module scope. `createPageCodec(module)` with the imported `derived/codec.wasm` avoids the compile.
- A store keeps keyframe rows and delta rows, so the bytes it holds exceed the latest state by the delta rows since the last keyframe.
- Request-time cost and the platform's memory charge are measured in the [study](../studies/derived-memory.md), not in this page.

## Reference

- [Continuation](continuation.md) for `saveCheckpoint`, `loadCheckpoint`, `runSlice`, the plain stores and [Paged Guests](continuation.md#paged-guests), which keep a heap larger than the guest's memory as derived checkpoint pages
- [Memory](memory.md) for `ElasticRegion`, `SyncHolder` and the growth governor
- [Boot](boot.md) for boot images, whose module digest identifies the module image
- [Derived Memory](../studies/derived-memory.md) for the measurements behind each default
- [Technical Report](../../TECHNICAL_REPORT.md#derived-memory)
