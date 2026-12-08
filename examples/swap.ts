import { createSwap, type Layout } from '@gmitch215/folio/swap';

// a 24-page heap behind 4 frames; the table and identity pages are pages 0 to 3
const PAGE = 65536;
const layout: Layout = {
	tableBase: 0,
	identity: [[0, 4]],
	heapStart: 4,
	frameRuns: [[4, 8]]
};
const swap = createSwap({ layout, frames: 4, logicalBytes: 28 * PAGE });

// each page gets a tag, which forces evictions because only 4 pages stay resident
for (let page = 4; page < 28; page++) swap.heap.write(page * PAGE, Uint8Array.of(page));

let sum = 0;
for (let page = 4; page < 28; page++) sum += swap.heap.read(page * PAGE, 1)[0]!;

console.log('sum of page tags:', sum);
console.log('hard faults:', swap.pager.stats.hard, 'evictions:', swap.pager.stats.evictions);
console.log('bytes held:', swap.residency().total, 'of which stores:', swap.residency().stores);
