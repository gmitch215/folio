import assert from 'node:assert/strict';
import { test } from 'vitest';
import { codecPageBytes } from '../../../src/derived/codec.ts';
import { priceChain, priceImage } from '../../../src/derived/price.ts';

const P = codecPageBytes;

function image(pages: number, seed: number): Uint8Array {
	const out = new Uint8Array(pages * P);
	const view = new DataView(out.buffer);
	for (let p = 0; p < pages; p++) {
		if (p % 4 === 0) continue;
		for (let i = 0; i < P / 8; i++)
			view.setBigUint64(p * P + i * 8, BigInt(((i + p + seed) * 13) % 700) << 3n, true);
	}
	return out;
}

test('a first image costs the same alone and incrementally', () => {
	const a = image(16, 1);
	const price = priceImage(a, undefined);
	assert.equal(price.pages, 16);
	assert.equal(price.zeroPages, 4);
	assert.equal(price.standaloneBytes, price.incrementalBytes);
	assert.ok(price.standaloneBytes < price.rawBytes / 2);
	assert.equal(price.standaloneMembers.zero, 4);
});

test('an unchanged image costs two bytes a page against its parent', () => {
	const a = image(16, 2);
	const price = priceImage(a.slice(), a);
	assert.equal(price.unchangedPages, 16);
	assert.equal(price.incrementalBytes, 32);
	assert.equal(price.incrementalMembers.same, 16);
});

test('an edited page is priced with the one-byte frame against its parent', () => {
	const a = image(16, 3);
	const b = a.slice();
	b[5 * P + 100] = b[5 * P + 100]! ^ 0xff;
	const price = priceImage(b, a);
	assert.equal(price.unchangedPages, 15);
	assert.equal((price.incrementalMembers.temporal ?? 0) + (price.incrementalMembers.xr ?? 0), 1);
	assert.ok(price.incrementalBytes < 15 * 2 + 2 + 60);
});

test('a chain reports expansion over all images', () => {
	const a = image(16, 4);
	const b = a.slice();
	b[2 * P + 9] = 77;
	const chain = priceChain([a, b, b.slice()]);
	assert.equal(chain.images.length, 3);
	assert.equal(chain.rawBytes, 3 * 16 * P);
	assert.ok(chain.incrementalExpansion > chain.standaloneExpansion);
});

test('the module image makes unwritten pages cheap', () => {
	const m = image(16, 5);
	const written = m.slice();
	written[3 * P + 1] = written[3 * P + 1]! ^ 1;
	const withModule = priceImage(written, undefined, { module: m });
	const without = priceImage(written, undefined);
	assert.ok(withModule.standaloneBytes < without.standaloneBytes / 2);
	assert.ok((withModule.standaloneMembers.module ?? 0) >= 11);
});

test('a trailing partial page is ignored', () => {
	const a = new Uint8Array(P * 2 + 100);
	assert.equal(priceImage(a, undefined).pages, 2);
});
