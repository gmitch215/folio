import type { ElasticSql } from '../../memory/elastic-sql.ts';
import { sqlHolder } from '../../memory/elastic-sql.ts';
import { ElasticRegion, type ElasticOptions, type SyncHolder } from '../../memory/elastic.ts';
import { createPageCodec, type PageCodec } from '../codec.ts';
import { derivedHolder, type DerivedHolderOptions } from '../holder.ts';
import { swapResidency, type SwapResidency } from './residency.ts';

export interface SwapRegionOptions extends ElasticOptions {
	/** Durable Object SQL handle; when set the chunks go to SQL rows instead of the derived holder. */
	sql?: ElasticSql;
	/** SQL table of the chunks, default `folio_elastic`. Only with `sql`. */
	sqlTable?: string;
	/** SQL region name, default `default`. Only with `sql`. */
	sqlRegion?: string;
	/** Codec of the derived holder, default `createPageCodec()`. Unused with `sql`. */
	codec?: PageCodec;
	/** Options of the derived holder. Unused with `sql`. */
	holderOptions?: DerivedHolderOptions;
}

/** An `ElasticRegion` over a derived or SQL tier that can report its residency. */
export class SwapRegion extends ElasticRegion {
	/** Frames of the window, as given to the constructor. */
	readonly frameCount: number;
	private readonly chunkStored: () => number;

	constructor(options: ElasticOptions, holder: SyncHolder, chunkStored: () => number) {
		super({ ...options, holder });
		this.frameCount = options.frames;
		this.chunkStored = chunkStored;
	}

	/** Bytes of the chunk frames plus the holder's bytes held in isolate memory. */
	residency(): SwapResidency {
		return swapResidency({
			frameBytes: this.frameCount * this.chunkBytes,
			stores: [{ residentBytes: this.chunkStored() }]
		});
	}
}

/**
 * A region whose cold chunks sit in a derived holder (the default) or in SQL rows when `sql` is given.
 * The derived holder's stored bytes count as isolate memory; SQL rows do not.
 */
export function swapRegion(options: SwapRegionOptions): SwapRegion {
	const { sql, sqlTable, sqlRegion, codec, holderOptions, ...layout } = options;
	if (sql) return new SwapRegion(layout, sqlHolder(sql, sqlTable, sqlRegion), () => 0);
	const holder = derivedHolder(codec ?? createPageCodec(), holderOptions);
	return new SwapRegion(layout, holder, () => holder.stats().storedBytes);
}
