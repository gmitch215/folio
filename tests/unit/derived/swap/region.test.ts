import { DatabaseSync } from 'node:sqlite';
import { expect, test } from 'vitest';
import { swapRegion } from '../../../../src/derived/swap/region.ts';
import type { ElasticSql } from '../../../../src/memory/elastic-sql.ts';

const chunk = 65536;

function pattern(bytes: number, seed: number): Uint8Array {
	const out = new Uint8Array(bytes);
	for (let i = 0; i < bytes; i++) out[i] = (i * 131 + seed * 17) & 255;
	return out;
}

function sqliteOver(db: DatabaseSync): ElasticSql {
	return {
		exec(query, ...bindings) {
			const args = bindings.map((v) => (v instanceof ArrayBuffer ? new Uint8Array(v) : v));
			const statement = db.prepare(query);
			if (/^\s*SELECT/i.test(query)) {
				const rows = statement.all(...args) as Record<string, unknown>[];
				return { toArray: () => rows };
			}
			statement.run(...args);
			return { toArray: () => [] };
		}
	};
}

test('a region over the derived tier reads back what it wrote after eviction', () => {
	const region = swapRegion({ byteLength: 4 * chunk, chunkBytes: chunk, frames: 2 });
	const data = pattern(4 * chunk, 3);
	region.write(0, data);
	region.flush();
	const back = new Uint8Array(4 * chunk);
	region.read(0, back);
	expect(back).toEqual(data);
});

test('residency counts the chunk frames and the derived holder bytes, and the sum is the total', () => {
	const region = swapRegion({ byteLength: 4 * chunk, chunkBytes: chunk, frames: 2 });
	region.write(0, pattern(4 * chunk, 5));
	region.flush();
	const residency = region.residency();
	expect(residency.frames).toBe(2 * chunk);
	expect(residency.stores).toBeGreaterThan(0);
	expect(residency.total).toBe(residency.frames + residency.stores);
	expect(residency.translationTable).toBe(0);
	expect(residency.notCounted.length).toBeGreaterThan(0);
});

test('a region over SQL rows holds no bytes in isolate memory', () => {
	const db = new DatabaseSync(':memory:');
	const region = swapRegion({
		byteLength: 4 * chunk,
		chunkBytes: chunk,
		frames: 2,
		sql: sqliteOver(db)
	});
	const data = pattern(4 * chunk, 7);
	region.write(0, data);
	region.flush();
	const back = new Uint8Array(4 * chunk);
	region.read(0, back);
	expect(back).toEqual(data);
	const residency = region.residency();
	expect(residency.stores).toBe(0);
	expect(residency.frames).toBe(2 * chunk);
	const rows = db.prepare('SELECT COUNT(*) AS n FROM folio_elastic').get() as { n: number };
	expect(rows.n).toBe(4);
});

test('a region that is never written counts only its frames', () => {
	const region = swapRegion({ byteLength: 2 * chunk, chunkBytes: chunk, frames: 1 });
	const residency = region.residency();
	expect(residency.stores).toBe(0);
	expect(residency.total).toBe(chunk);
});
