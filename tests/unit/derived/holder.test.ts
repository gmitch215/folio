import assert from 'node:assert/strict';
import { test } from 'vitest';
import { createPageCodec } from '../../../src/derived/codec.ts';
import { derivedHolder, type HolderCodec } from '../../../src/derived/holder.ts';
import { ElasticRegion } from '../../../src/memory/elastic.ts';

// a codec that stores a page as one tag byte and its bytes xored with 0x5a, so a holder that skips
// decode, or decodes into the wrong page, reads back wrong bytes
function xorCodec(pageBytes = 4096): HolderCodec & { encodes: number; decodes: number } {
	return {
		pageBytes,
		encodes: 0,
		decodes: 0,
		encode(page) {
			this.encodes++;
			const out = new Uint8Array(page.length + 1);
			out[0] = 7;
			for (let i = 0; i < page.length; i++) out[i + 1] = page[i]! ^ 0x5a;
			return out;
		},
		decode(encoded, into) {
			this.decodes++;
			assert.equal(encoded[0], 7);
			assert.equal(encoded.length, into.length + 1);
			for (let i = 0; i < into.length; i++) into[i] = encoded[i + 1]! ^ 0x5a;
		}
	};
}

function filled(n: number, seed: number): Uint8Array {
	const out = new Uint8Array(n);
	for (let i = 0; i < n; i++) out[i] = (i * 31 + seed * 17 + (i >> 7)) & 0xff;
	return out;
}

test('a region over a derived holder reads back every byte through evictions', () => {
	const codec = xorCodec();
	const holder = derivedHolder(codec);
	const region = new ElasticRegion({
		byteLength: 16 * 8192,
		chunkBytes: 8192,
		frames: 2,
		holder
	});
	const data = filled(16 * 8192, 3);
	data.fill(0, 5 * 8192 + 4096, 6 * 8192);
	data.fill(0, 9 * 8192, 10 * 8192);
	region.write(0, data);
	region.flush();
	const back = new Uint8Array(data.length);
	region.read(0, back);
	assert.deepEqual(back, data);
	const s = holder.stats();
	assert.equal(s.chunks, 16);
	assert.equal(s.zeroChunks, 1);
	assert.equal(s.zeroPages, 3);
	assert.equal(s.encodedPages, 29);
	assert.ok(region.stats().evictions >= 14);
	assert.ok(s.decodedPages > 0 && codec.decodes === s.decodedPages);
});

test('the real codec shrinks structured chunks and reads them back exactly', () => {
	const codec = createPageCodec();
	const holder = derivedHolder(codec);
	const region = new ElasticRegion({
		byteLength: 8 * 65536,
		chunkBytes: 65536,
		frames: 2,
		holder
	});
	const data = new Uint8Array(8 * 65536);
	const view = new DataView(data.buffer);
	for (let i = 0; i < data.length / 8; i++)
		if (i % 5 !== 0) view.setBigUint64(i * 8, BigInt((i * 7) % 3000) << 3n, true);
	data.fill(0, 3 * 65536, 4 * 65536);
	region.write(0, data);
	region.flush();
	const back = new Uint8Array(data.length);
	region.read(0, back);
	assert.deepEqual(back, data);
	const s = holder.stats();
	assert.ok(s.storedBytes < data.length / 2, `stored ${s.storedBytes}`);
	assert.equal(s.zeroChunks, 1);
});

test('the module image predicts chunks the program has not written', () => {
	const codec = createPageCodec();
	const image = filled(4 * 4096, 9);
	const plain = derivedHolder(codec);
	const predicted = derivedHolder(codec, { module: image });
	const chunk = image.slice(2 * 4096, 4 * 4096);
	chunk[10] = chunk[10]! ^ 1;
	plain.write(1, 1, chunk);
	predicted.write(1, 1, chunk);
	const into = new Uint8Array(8192);
	assert.equal(predicted.read(1, into), 1);
	assert.deepEqual(into, chunk);
	assert.ok(predicted.stats().storedBytes < 400, `stored ${predicted.stats().storedBytes}`);
	assert.ok(plain.stats().storedBytes > predicted.stats().storedBytes * 4);
});

test('stored bytes count length prefixes, a zero page costs 2 bytes and a zero chunk nothing', () => {
	const holder = derivedHolder(xorCodec());
	const chunk = new Uint8Array(8192);
	holder.write(0, 1, chunk);
	assert.equal(holder.stats().storedBytes, 0);
	chunk.set(filled(4096, 1));
	holder.write(1, 1, chunk);
	assert.equal(holder.stats().storedBytes, 2 + 4097 + 2);
	const into = new Uint8Array(8192).fill(9);
	assert.equal(holder.read(1, into), 1);
	assert.deepEqual(into, chunk);
	assert.equal(holder.read(0, into), 1);
	assert.ok(into.every((b) => b === 0));
	assert.equal(holder.read(2, into), undefined);
});

test('a rewrite replaces the chunk without counting it twice', () => {
	const holder = derivedHolder(xorCodec());
	holder.write(3, 1, filled(8192, 2));
	holder.write(3, 2, new Uint8Array(8192));
	const s = holder.stats();
	assert.deepEqual([s.chunks, s.zeroChunks, s.zeroPages, s.storedBytes], [1, 1, 2, 0]);
	holder.write(3, 3, filled(8192, 4));
	const t = holder.stats();
	assert.deepEqual([t.chunks, t.zeroChunks, t.zeroPages, t.storedBytes], [1, 0, 0, 2 * 4099]);
	const into = new Uint8Array(8192);
	assert.equal(holder.read(3, into), 3);
	assert.deepEqual(into, filled(8192, 4));
});

test('codec time is measured with the clock given', () => {
	let t = 0;
	const holder = derivedHolder(xorCodec(), { now: () => (t += 5) });
	holder.write(0, 1, filled(4096, 1));
	holder.read(0, new Uint8Array(4096));
	const s = holder.stats();
	assert.equal(s.encodeMs, 5);
	assert.equal(s.decodeMs, 5);
});

test('bad codec output, ragged chunks and bad page sizes are refused', () => {
	const empty: HolderCodec = {
		pageBytes: 4096,
		encode: () => new Uint8Array(0),
		decode: () => {}
	};
	assert.throws(() => derivedHolder(empty).write(0, 1, filled(4096, 1)), /1 to 65535 fit/);
	const huge: HolderCodec = { ...empty, encode: () => new Uint8Array(70000) };
	assert.throws(() => derivedHolder(huge).write(0, 1, filled(4096, 1)), /70000 bytes/);
	assert.throws(
		() => derivedHolder(xorCodec()).write(0, 1, new Uint8Array(6000)),
		/whole number/
	);
	assert.throws(() => derivedHolder(xorCodec(6)), /multiple of 4/);
});

test('a zero page at an unaligned offset is still seen as zero', () => {
	const holder = derivedHolder(xorCodec(8));
	const buf = new Uint8Array(17);
	holder.write(0, 1, buf.subarray(1, 17));
	assert.equal(holder.stats().zeroChunks, 1);
});

function structured(chunks: number): Uint8Array {
	const data = new Uint8Array(chunks * 65536);
	const view = new DataView(data.buffer);
	for (let i = 0; i < data.length / 8; i++)
		if (i % 5 !== 0) view.setBigUint64(i * 8, BigInt((i * 7) % 3000) << 3n, true);
	return data;
}

for (const mode of ['zstd', 'derived', 'pages'] as const) {
	test(`${mode} mode reads 64 KiB chunks back exactly through evictions`, () => {
		const holder = derivedHolder(createPageCodec(), { mode });
		const region = new ElasticRegion({
			byteLength: 8 * 65536,
			chunkBytes: 65536,
			frames: 2,
			holder
		});
		const data = structured(8);
		data.fill(0, 3 * 65536, 4 * 65536);
		for (let i = 0; i < 4096; i++) data[5 * 65536 + i] = (i * 31) & 0xff;
		region.write(0, data);
		region.flush();
		const back = new Uint8Array(data.length);
		region.read(0, back);
		assert.deepEqual(back, data);
		const s = holder.stats();
		assert.equal(s.zeroChunks, 1);
		assert.ok(s.storedBytes < data.length / 2, `${mode} stored ${s.storedBytes}`);
	});
}

test('the default mode of a block codec is zstd and beats per-page frames on repeats across pages', () => {
	const record = new Uint8Array(700);
	for (let i = 0; i < record.length; i++) record[i] = (i * 131 + 7) & 0xff;
	const chunk = new Uint8Array(65536);
	for (let at = 0; at < chunk.length; at += 700 + (at % 13))
		chunk.set(record.subarray(0, Math.min(700, chunk.length - at)), at);
	const sizes: Record<string, number> = {};
	for (const mode of ['zstd', 'pages'] as const) {
		const holder = derivedHolder(createPageCodec(), { mode });
		holder.write(0, 1, chunk);
		const into = new Uint8Array(65536);
		assert.equal(holder.read(0, into), 1);
		assert.deepEqual(into, chunk);
		sizes[mode] = holder.stats().storedBytes;
	}
	assert.ok(sizes.zstd! < sizes.pages!, JSON.stringify(sizes));
	const dflt = derivedHolder(createPageCodec());
	dflt.write(0, 1, chunk);
	assert.equal(dflt.stats().storedBytes, sizes.zstd);
});

test('a codec without block methods holds per page and refuses block modes', () => {
	assert.throws(() => derivedHolder(xorCodec(), { mode: 'zstd' }), /encodeBlock/);
	const holder = derivedHolder(xorCodec());
	holder.write(0, 1, filled(65536, 1));
	assert.equal(holder.stats().encodedPages, 16);
});
