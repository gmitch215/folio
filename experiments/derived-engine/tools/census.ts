import { DatabaseSync } from 'node:sqlite';

type Cell = string | number | null;
type Table = { title: string; headers: string[]; rows: Cell[][] };
type Section = { title: string; facts: [string, Cell][]; tables: Table[] };

const args = process.argv.slice(2);
const file = args.find((a) => !a.startsWith('--'));
if (!file) {
	process.stderr.write('usage: node tools/census.ts <engine.db> [--json]\n');
	process.exit(1);
}
const db = new DatabaseSync(file, { readOnly: true });
const one = <T>(sql: string, ...bind: string[] | number[]): T => db.prepare(sql).get(...bind) as T;
const all = <T>(sql: string): T[] => db.prepare(sql).all() as T[];
const num = (v: unknown): number => Number(v ?? 0);
const GIB = 1024 ** 3;
const iso = (s: number | null): string | null =>
	s ? new Date(s * 1000).toISOString().replace('.000Z', 'Z') : null;
const round = (x: number, places = 2): number => Math.round(x * 10 ** places) / 10 ** places;
const hours = (secs: number): number => round(secs / 3600);

function reason(raw: string | null): string {
	const text = (raw ?? 'none')
		.replace(/\s+/g, ' ')
		.replace(/https?:\/\/\S+/g, '<url>')
		.replace(/(adapter|hydrate) [^ ]*[-_/][^ ]*/g, '$1 <id>');
	const http = text.match(/\(http (\d+)\)/);
	return `${text.replace(/\s*\(.*$/, '')}${http ? ` (http ${http[1]})` : ''}`.slice(0, 100);
}

function groupReasons(
	rows: { key: string; error: string | null; n: number }[],
	top: number
): Cell[][] {
	const acc = new Map<string, number>();
	for (const r of rows) {
		const k = JSON.stringify([r.key, reason(r.error)]);
		acc.set(k, (acc.get(k) ?? 0) + r.n);
	}
	return [...acc]
		.sort((a, b) => b[1] - a[1])
		.slice(0, top)
		.map(([k, n]) => [...(JSON.parse(k) as string[]), n]);
}

const sections: Section[] = [];

{
	const run = one<{ id: number; label: string; started: number }>(
		'SELECT id, label, started FROM runs ORDER BY id LIMIT 1'
	);
	const ctl = (k: string): number =>
		num(one<{ v: string } | undefined>('SELECT v FROM control WHERE k = ?', k)?.v);
	const lastHb = ctl('daemon:hb');
	const cp = one<{ hours: number; at: number; uptime_s: number }>(
		'SELECT hours, at, uptime_s FROM checkpoints ORDER BY hours DESC LIMIT 1'
	);
	const lastEvent = num(one<{ t: number }>('SELECT max(at) AS t FROM events').t);
	const lastAnalysis = num(one<{ t: number }>('SELECT max(at) AS t FROM analysis_runs').t);
	const lastJob = num(one<{ t: number }>('SELECT max(updated) AS t FROM jobs').t);
	const uptime = ctl('uptime:1');
	sections.push({
		title: 'Run',
		facts: [
			['run id', run.id],
			['run label', run.label],
			['start (runs.started)', iso(run.started)],
			['last heartbeat (control daemon:hb; runs has no end column)', iso(lastHb)],
			['last event (events.at)', iso(lastEvent)],
			['last analysis run (analysis_runs.at)', iso(lastAnalysis)],
			['last job write (jobs.updated)', iso(lastJob)],
			['wall time, start to last heartbeat (hours)', hours(lastHb - run.started)],
			['wall time (days)', round((lastHb - run.started) / 86400)],
			['current daemon started (control daemon:started)', iso(ctl('daemon:started'))],
			['engine uptime, run 1 (control uptime:1, hours)', hours(uptime)],
			['engine uptime (days)', round(uptime / 86400)],
			['last checkpoint (hours after start)', cp.hours],
			['last checkpoint written', iso(cp.at)],
			['uptime at last checkpoint (hours)', hours(cp.uptime_s)],
			['machine', 'AMD Ryzen 9 9900X (12 cores, 24 threads), NVIDIA RTX 4070']
		],
		tables: []
	});
}

{
	const bins = one<{
		n: number;
		distinct: number;
		fams: number;
		famRows: number;
		merged: number;
	}>(
		`SELECT count(*) AS n, count(DISTINCT sha256) AS distinct_sha,
			(SELECT count(DISTINCT family) FROM binaries WHERE family IS NOT NULL) AS fams,
			(SELECT count(*) FROM families) AS famRows,
			(SELECT count(*) FROM families WHERE merged_into IS NOT NULL AND merged_into <> 0) AS merged
		FROM binaries`
	);
	const items = one<{
		total: number;
		fetched: number;
		discarded: number;
		failed: number;
		bytes: number;
	}>(
		`SELECT count(*) AS total, sum(status='done') AS fetched, sum(status='discarded') AS discarded,
			sum(status='failed') AS failed, coalesce(sum(CASE WHEN status='done' THEN bytes END), 0) AS bytes FROM items`
	);
	const jobDone = (stage: string): number =>
		num(
			one<{ n: number }>(
				"SELECT count(*) AS n FROM jobs WHERE stage = ? AND status = 'done'",
				stage
			).n
		);
	const binStages = all<{ stage: string; status: string; n: number }>(
		'SELECT stage, status, count(*) AS n FROM binaries GROUP BY stage, status ORDER BY stage, status'
	);
	const itemDiscards = all<{ key: string; error: string | null; n: number }>(
		"SELECT 'items' AS key, error, count(*) AS n FROM items WHERE status = 'discarded' GROUP BY error"
	);
	const jobDiscards = all<{ key: string; error: string | null; n: number }>(
		"SELECT stage AS key, error, count(*) AS n FROM jobs WHERE status = 'discarded' GROUP BY stage, error"
	);
	const binDiscarded = one<{ n: number }>(
		"SELECT count(*) AS n FROM binaries WHERE status <> 'done'"
	).n;
	const adapters = one<{ n: number }>('SELECT count(*) AS n FROM adapters');
	const adaptJobs = one<{ n: number }>('SELECT count(*) AS n FROM adapt_jobs');
	const wl = one<{ n: number; ok: number; verified: number; adapters: number; fams: number }>(
		`SELECT count(*) AS n, sum(ok) AS ok, sum(verified = 1) AS verified,
			count(DISTINCT adapter) AS adapters, count(DISTINCT wfamily) AS fams FROM workloads`
	);
	const hyd = all<{ status: string; n: number }>(
		'SELECT status, count(*) AS n FROM hydrate GROUP BY status'
	);
	const sources = all<{
		kind: string;
		sources: number;
		done: number;
		discarded: number;
		failed: number;
	}>(
		`SELECT kind, count(*) AS sources, sum(status='done') AS done, sum(status='discarded') AS discarded,
			sum(status='failed') AS failed FROM sources GROUP BY kind ORDER BY sources DESC`
	);
	const itemsByKind = all<{
		kind: string;
		items: number;
		fetched: number;
		discarded: number;
		failed: number;
		bytes: number;
	}>(
		`SELECT s.kind AS kind, count(*) AS items, sum(i.status='done') AS fetched,
			sum(i.status='discarded') AS discarded, sum(i.status='failed') AS failed,
			coalesce(sum(CASE WHEN i.status='done' THEN i.bytes END), 0) AS bytes
		FROM items i JOIN sources s ON s.id = i.source GROUP BY s.kind ORDER BY items DESC`
	);
	const splits = all<{ split: string; n: number }>(
		`SELECT CASE split WHEN 0 THEN 'train' WHEN 1 THEN 'validation' WHEN 2 THEN 'test' ELSE 'unassigned' END AS split,
			count(*) AS n FROM binaries GROUP BY split ORDER BY n DESC`
	);
	sections.push({
		title: 'Inputs',
		facts: [
			['sources', sources.reduce((a, r) => a + r.sources, 0)],
			['items (fetch targets)', items.total],
			['items fetched (status done)', items.fetched],
			['items fetched, bytes (status done, items.bytes)', items.bytes],
			['items discarded', items.discarded],
			['items failed', items.failed],
			['extract jobs done', jobDone('extract')],
			['binaries (extracted, distinct sha256)', bins.n],
			['binaries statically analysed (static jobs done)', jobDone('static')],
			['binaries not done (binaries.status <> done)', binDiscarded],
			['distinct binary hashes', bins.distinct_sha],
			['binary families (distinct family ids on binaries)', bins.fams],
			['family rows (families table)', bins.famRows],
			['family rows merged into another family', bins.merged],
			[
				'runnable binaries',
				one<{ n: number }>('SELECT count(*) AS n FROM binaries WHERE runnable = 1').n
			],
			['adapters', adapters.n],
			['adapter jobs', adaptJobs.n],
			['workloads (runs)', wl.n],
			['workloads ok', num(wl.ok)],
			['workloads verified', num(wl.verified)],
			['adapters with workloads', wl.adapters],
			['workload families (distinct wfamily)', wl.fams],
			['hydrate ok', num(hyd.find((r) => r.status === 'ok')?.n)],
			['hydrate failed', num(hyd.find((r) => r.status === 'failed')?.n)]
		],
		tables: [
			{
				title: 'Sources by kind',
				headers: ['kind', 'sources', 'done', 'discarded', 'failed'],
				rows: sources.map((r) => [r.kind, r.sources, r.done, r.discarded, r.failed])
			},
			{
				title: 'Items by source kind',
				headers: ['kind', 'items', 'fetched', 'discarded', 'failed', 'bytes fetched'],
				rows: itemsByKind.map((r) => [
					r.kind,
					r.items,
					r.fetched,
					r.discarded,
					r.failed,
					r.bytes
				])
			},
			{
				title: 'Binaries by stage and status',
				headers: ['stage', 'status', 'binaries'],
				rows: binStages.map((r) => [r.stage, r.status, r.n])
			},
			{
				title: 'Item discard reasons (URLs replaced, detail dropped except HTTP status, top 15)',
				headers: ['group', 'reason', 'items'],
				rows: groupReasons(itemDiscards, 15)
			},
			{
				title: 'Job discard reasons by stage (top 20)',
				headers: ['stage', 'reason', 'jobs'],
				rows: groupReasons(jobDiscards, 20)
			},
			{
				title: 'Binaries by split',
				headers: ['split', 'binaries'],
				rows: splits.map((r) => [r.split, r.n])
			},
			{
				title: 'Binaries by toolchain',
				headers: ['toolchain', 'binaries'],
				rows: all<{ toolchain: string | null; n: number }>(
					'SELECT toolchain, count(*) AS n FROM binaries GROUP BY toolchain ORDER BY n DESC'
				).map((r) => [r.toolchain ?? 'null', r.n])
			},
			{
				title: 'Binaries by domain',
				headers: ['domain', 'binaries'],
				rows: all<{ domain: string | null; n: number }>(
					'SELECT domain, count(*) AS n FROM binaries GROUP BY domain ORDER BY n DESC'
				).map((r) => [r.domain ?? 'null', r.n])
			},
			{
				title: 'Workloads by family (top 25 of the distinct families in the facts)',
				headers: ['wfamily', 'workloads', 'ok', 'verified'],
				rows: all<{ wfamily: string | null; n: number; ok: number; verified: number }>(
					`SELECT wfamily, count(*) AS n, sum(ok) AS ok, sum(verified = 1) AS verified
					FROM workloads GROUP BY wfamily ORDER BY n DESC, wfamily LIMIT 25`
				).map((r) => [r.wfamily ?? 'null', r.n, num(r.ok), num(r.verified)])
			}
		]
	});
}

{
	const scope = `FROM snapshots s JOIN binaries b ON b.id = s.binary
		LEFT JOIN runs_dyn r ON r.id = s.run_dyn LEFT JOIN snap_stats t ON t.snapshot = s.id`;
	const q = 'CASE WHEN s.ladder = 5 THEN COALESCE(r.q, b.q) ELSE b.q END';
	const byLadder = all<{ ladder: number; q: number; n: number; bytes: number }>(
		`SELECT s.ladder AS ladder, ${q} AS q, count(*) AS n, coalesce(sum(json_extract(t.json, '$.raw_bytes')), 0) AS bytes
		${scope} WHERE s.status = 'priced' GROUP BY 1, 2 ORDER BY 1, 2`
	);
	const pop = all<{ population: string; split: string; n: number; bytes: number }>(
		`SELECT CASE WHEN b.domain = 'synthetic' THEN 'synthetic' WHEN s.ladder = 4 THEN 'instantiate' ELSE 'real' END AS population,
			CASE b.split WHEN 0 THEN 'train' WHEN 1 THEN 'validation' WHEN 2 THEN 'test' ELSE 'unassigned' END AS split,
			count(*) AS n, coalesce(sum(json_extract(t.json, '$.raw_bytes')), 0) AS bytes
		${scope} WHERE s.status = 'priced' GROUP BY 1, 2 ORDER BY 1, 2`
	);
	const totals = one<{
		n: number;
		bytes: number;
		noStats: number;
		pending: number;
		flagged: number;
	}>(
		`SELECT sum(s.status = 'priced') AS n,
			coalesce(sum(CASE WHEN s.status = 'priced' THEN json_extract(t.json, '$.raw_bytes') END), 0) AS bytes,
			sum(s.status = 'priced' AND t.snapshot IS NULL) AS noStats,
			sum(s.status = 'pending') AS pending, sum(s.validation = 1) AS flagged
		${scope}`
	);
	sections.push({
		title: 'Snapshots',
		facts: [
			['priced snapshots', totals.n],
			['priced snapshots, raw bytes (snap_stats.raw_bytes)', totals.bytes],
			['priced snapshots, raw GiB', round(totals.bytes / GIB)],
			['priced snapshots without a snap_stats row', totals.noStats],
			['pending snapshots', totals.pending],
			['snapshots flagged validation = 1', totals.flagged]
		],
		tables: [
			{
				title: 'Priced snapshots by ladder and Q (Q: ladder 5 takes runs_dyn.q, others binaries.q)',
				headers: ['ladder', 'Q', 'snapshots', 'raw bytes', 'raw GiB'],
				rows: byLadder.map((r) => [r.ladder, r.q, r.n, r.bytes, round(r.bytes / GIB)])
			},
			{
				title: 'Priced snapshots by population and split (split from binaries.split)',
				headers: ['population', 'split', 'snapshots', 'raw bytes', 'raw GiB'],
				rows: pop.map((r) => [r.population, r.split, r.n, r.bytes, round(r.bytes / GIB)])
			}
		]
	});
}

{
	const stages = all<{
		stage: string;
		done: number;
		discarded: number;
		failed: number;
		pending: number;
		first: number | null;
		last: number | null;
	}>(
		`SELECT stage, sum(status = 'done') AS done, sum(status = 'discarded') AS discarded,
			sum(status = 'failed') AS failed, sum(status = 'pending') AS pending,
			min(CASE WHEN status = 'done' THEN updated END) AS first,
			max(CASE WHEN status = 'done' THEN updated END) AS last
		FROM jobs GROUP BY stage ORDER BY stage`
	);
	const noStamp = one<{ n: number }>(
		'SELECT count(*) AS n FROM jobs WHERE updated IS NULL OR updated = 0'
	);
	const rate = (stage: string): number | null => {
		const s = stages.find((r) => r.stage === stage);
		if (!s || !s.first || !s.last || s.last <= s.first) return null;
		return round(num(s.done) / ((s.last - s.first) / 3600));
	};
	const priced = stages.find((r) => r.stage === 'price');
	sections.push({
		title: 'Jobs',
		facts: [
			['jobs without a timestamp (updated null or 0)', noStamp.n],
			['priced snapshots per hour while active (price stage)', rate('price')],
			['M13 jobs per hour while active (m13 stage)', rate('m13')],
			['price stage done', num(priced?.done)]
		],
		tables: [
			{
				title: 'Jobs by stage (first and last completion from jobs.updated of done rows)',
				headers: [
					'stage',
					'done',
					'failed',
					'discarded',
					'pending',
					'first done',
					'last done',
					'done per hour while active'
				],
				rows: stages.map((r) => [
					r.stage,
					num(r.done),
					num(r.failed),
					num(r.discarded),
					num(r.pending),
					iso(r.first),
					iso(r.last),
					rate(r.stage)
				])
			}
		]
	});
}

{
	type Program = { program: string };
	type Epoch = {
		epoch: number;
		evaluated: number;
		page_evals: number;
		elapsed_s: number;
		population: number;
		promoted: number;
		val_promotion: number;
		train?: number;
		train_q4?: number;
		promotion_check?: { top: Program[] };
		frontier?: { decode_ns: number }[];
	};
	const epochs = all<{ json: string }>('SELECT json FROM discovery ORDER BY epoch').map(
		(r) => JSON.parse(r.json) as Epoch
	);
	const rates: number[] = [];
	let skipped = 0;
	let prev = { evaluated: 0, elapsed_s: 0 };
	for (const e of epochs) {
		const dE = e.evaluated - prev.evaluated;
		const dT = e.elapsed_s - prev.elapsed_s;
		if (dE < 0 || dT <= 0) skipped++;
		else rates.push(dE / dT);
		prev = e;
	}
	rates.sort((a, b) => a - b);
	const median = rates.length ? rates[Math.floor(rates.length / 2)] : null;
	const p90 = rates.length
		? rates[Math.min(rates.length - 1, Math.ceil(0.9 * rates.length) - 1)]
		: null;
	const last = epochs.at(-1);
	const withCheck = epochs.filter((e) => e.promotion_check);
	const frontier = epochs.flatMap((e) => e.frontier ?? []);
	const candidates = new Set(
		withCheck.flatMap((e) => (e.promotion_check?.top ?? []).map((c) => c.program))
	);
	const promotedEpochs = epochs.filter((e) => e.promoted > 0);
	const pools = one<{ n: number; families: number }>(
		'SELECT count(*) AS n, count(DISTINCT family) AS families FROM sample_pool'
	);
	const trainLast = [...epochs].reverse().find((e) => e.train !== undefined);
	sections.push({
		title: 'Discovery (GPU)',
		facts: [
			['epochs (discovery rows)', epochs.length],
			['first epoch', epochs[0]?.epoch ?? null],
			['last epoch', last?.epoch ?? null],
			['programs evaluated, total (last epoch, cumulative counter)', last?.evaluated ?? null],
			['page evaluations, total (last epoch)', last?.page_evals ?? null],
			[
				'per-epoch rate, programs per second: median',
				median === null ? null : round(median, 1)
			],
			['per-epoch rate, programs per second: p90', p90 === null ? null : round(p90, 1)],
			['epoch transitions skipped (counter went down or time did not advance)', skipped],
			[
				'population per epoch (distinct values)',
				[...new Set(epochs.map((e) => e.population))].join(', ')
			],
			['sample pool rows (sample_pool)', pools.n],
			['sample pool families (sample_pool)', pools.families],
			['train samples per epoch, last epoch that reports it', trainLast?.train ?? null],
			[
				'train samples from Q4 per epoch, last epoch that reports it',
				trainLast?.train_q4 ?? null
			],
			['frontier entries, all epochs (epoch frontier list)', frontier.length],
			['frontier entries with decode_ns > 0', frontier.filter((f) => f.decode_ns > 0).length],
			['candidates: distinct programs in any promotion_check.top', candidates.size],
			['epochs with a promotion_check', withCheck.length],
			['promotions: sum of per-epoch promoted', epochs.reduce((a, e) => a + e.promoted, 0)],
			['promotions: epochs with promoted > 0', promotedEpochs.length],
			[
				'promotions: largest promoted in one epoch',
				Math.max(0, ...epochs.map((e) => e.promoted))
			]
		],
		tables: []
	});
}

{
	const byKind = all<{ kind: string; objects: number; bytes: number; rows: number }>(
		`SELECT kind, count(*) AS objects, coalesce(sum(bytes), 0) AS bytes, coalesce(sum(rows), 0) AS rows
		FROM shards WHERE status = 'uploaded' GROUP BY kind ORDER BY bytes DESC`
	);
	const totalObjects = byKind.reduce((a, r) => a + r.objects, 0);
	const totalBytes = byKind.reduce((a, r) => a + r.bytes, 0);
	const notUploaded = all<{ kind: string; status: string; n: number }>(
		"SELECT kind, status, count(*) AS n FROM shards WHERE status <> 'uploaded' GROUP BY kind, status"
	);
	const archive = one<{ shards: number; spool: number }>(
		`SELECT (SELECT count(*) FROM shards WHERE kind IN ('state', 'report')) AS shards,
			(SELECT count(*) FROM spool_files WHERE r2_key LIKE '%/runs/%/state/%' OR r2_key LIKE '%/runs/%/reports/%') AS spool`
	);
	sections.push({
		title: 'Storage',
		facts: [
			['uploaded R2 objects (shards)', totalObjects],
			['uploaded bytes (shards)', totalBytes],
			['uploaded GiB (shards)', round(totalBytes / GIB)],
			['largest kind by bytes', byKind[0]?.kind ?? null],
			['archive objects in shards (kinds state, report)', archive.shards],
			['archive keys in spool_files (runs/<run>/state and reports)', archive.spool]
		],
		tables: [
			{
				title: 'Uploaded R2 objects by shard kind',
				headers: ['kind', 'objects', 'bytes', 'GiB', 'rows'],
				rows: byKind.map((r) => [r.kind, r.objects, r.bytes, round(r.bytes / GIB), r.rows])
			},
			{
				title: 'Shards not uploaded',
				headers: ['kind', 'status', 'shards'],
				rows: notUploaded.map((r) => [r.kind, r.status, r.n])
			}
		]
	});
}

{
	const a = one<{ n: number; id: number | null; at: number | null }>(
		'SELECT count(*) AS n, max(id) AS id, max(at) AS at FROM analysis_runs'
	);
	const last = one<{ id: number; at: number }>(
		'SELECT id, at FROM analysis_runs ORDER BY id DESC LIMIT 1'
	);
	sections.push({
		title: 'Analysis runs',
		facts: [
			['analysis runs', a.n],
			['last analysis run id', last?.id ?? null],
			['last analysis run time', iso(last?.at ?? null)]
		],
		tables: []
	});
}

function md(v: Cell): string {
	if (v === null) return 'n/a';
	if (typeof v === 'number') return v.toLocaleString('en-US', { maximumFractionDigits: 2 });
	return v.replace(/\|/g, '\\|');
}

function markdown(): string {
	const out: string[] = ['# Census of the engine database', ''];
	sections.forEach((s, i) => {
		out.push(`## ${i + 1}. ${s.title}`, '');
		if (s.facts.length) {
			out.push('| item | value |', '| --- | --- |');
			for (const [k, v] of s.facts) out.push(`| ${md(k)} | ${md(v)} |`);
			out.push('');
		}
		for (const t of s.tables) {
			out.push(
				`### ${t.title}`,
				'',
				`| ${t.headers.join(' | ')} |`,
				`| ${t.headers.map(() => '---').join(' | ')} |`
			);
			for (const r of t.rows) out.push(`| ${r.map(md).join(' | ')} |`);
			out.push('');
		}
	});
	return out.join('\n');
}

if (args.includes('--json'))
	process.stdout.write(JSON.stringify({ source: file, sections }, null, '\t') + '\n');
else process.stdout.write(markdown() + '\n');
