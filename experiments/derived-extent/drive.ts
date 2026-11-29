import { execFileSync } from 'node:child_process';
import { mkdirSync, writeFileSync } from 'node:fs';
import { setTimeout as sleep } from 'node:timers/promises';
import {
	createApi,
	credentials,
	inventory,
	inventoryDiff,
	retire,
	wranglerPath
} from '../lib/cloudflare.ts';

// node experiments/derived-extent/drive.ts [--dry]
// Needs CLOUDFLARE_ACCOUNT_ID and CLOUDFLARE_API_TOKEN (the paid account) and the assets that
// prepare.ts writes to experiments/derived-extent/assets. The Worker URL and the account id are
// never printed or written.
const dry = process.argv.includes('--dry');
const ROUNDS = Number(process.env.ROUNDS ?? 3);
const GAP_MS = Number(process.env.GAP_MS ?? 65_000);
const SETTLE_MS = Number(process.env.SETTLE_MS ?? 150_000);
const arms = ['idle', 'full', 'extent'] as const;

const creds = credentials({
	FOLIO_CLOUDFLARE_ACCOUNT_ID: process.env.CLOUDFLARE_ACCOUNT_ID,
	FOLIO_CLOUDFLARE_API_TOKEN: process.env.CLOUDFLARE_API_TOKEN
});
const api = createApi(creds);
const stamp = Math.floor(Date.now() / 1000);
const main = `folio-derived-extent-${stamp}`;
const noop = `folio-derived-extent-noop-${stamp}`;

const requests = ROUNDS * (arms.length + 1);
console.log(
	JSON.stringify({
		price: {
			workers: 2,
			requests,
			cpuMsAtMost: requests * 2000,
			storageRows: 0,
			note: 'inside the included requests, CPU time and object requests; expected charge 0.00 USD'
		},
		stop: { requests: 200, cpuMs: 1_000_000 },
		cap: { perRunUsd: 5, totalUsd: 20 }
	})
);
if (dry) process.exit(0);

function deploy(config: string, name: string): string {
	const out = execFileSync(
		process.execPath,
		[wranglerPath(), 'deploy', '--config', config, '--name', name],
		{
			cwd: new URL('../..', import.meta.url),
			env: {
				...process.env,
				CLOUDFLARE_ACCOUNT_ID: creds.account,
				CLOUDFLARE_API_TOKEN: creds.token,
				WRANGLER_SEND_METRICS: 'false'
			},
			encoding: 'utf8',
			stdio: ['ignore', 'pipe', 'pipe']
		}
	);
	const url = /https:\/\/\S+\.workers\.dev/.exec(out)?.[0];
	if (!url) throw new Error(`could not read the URL of ${name}`);
	return url;
}

interface Drive {
	worker: string;
	arm: string;
	round: number;
	start: number;
	end: number;
	body: Record<string, unknown>;
}

async function drive(worker: string, base: string, arm: string, round: number): Promise<Drive> {
	const start = Date.now();
	const response = await fetch(`${base}/?run=${arm}-${round}-${stamp}&arm=${arm}`, {
		signal: AbortSignal.timeout(120_000)
	});
	const body = (await response.json()) as Record<string, unknown>;
	if (!response.ok) throw new Error(`${worker} ${arm} ${round}: status ${response.status}`);
	return { worker, arm, round, start, end: Date.now(), body };
}

const METER = `query ($a: String!, $ns: [String!], $from: Time!, $to: Time!) {
	viewer { accounts(filter: { accountTag: $a }) {
		durableObjectsPeriodicGroups(limit: 1000, filter: { namespaceId_in: $ns, datetime_geq: $from, datetime_leq: $to }, orderBy: [datetime_ASC]) {
			dimensions { datetime }
			max { memoryUsageBytes }
			sum { exceededMemoryErrors }
		}
	} }
}`;

async function meterRows(script: string, from: number, to: number) {
	const spaces = (await api('/workers/durable_objects/namespaces?per_page=100')) as {
		id: string;
		script: string;
	}[];
	const ns = spaces.filter((n) => n.script === script).map((n) => n.id);
	if (!ns.length) throw new Error(`no namespace for ${script}`);
	const res = await fetch('https://api.cloudflare.com/client/v4/graphql', {
		method: 'POST',
		headers: { authorization: `Bearer ${creds.token}`, 'content-type': 'application/json' },
		body: JSON.stringify({
			query: METER,
			variables: {
				a: creds.account,
				ns,
				from: new Date(from - 60_000).toISOString(),
				to: new Date(to + 60_000).toISOString()
			}
		})
	});
	const body = (await res.json()) as any;
	const groups = body?.data?.viewer?.accounts?.[0]?.durableObjectsPeriodicGroups ?? [];
	return groups.map((g: any) => ({
		at: Date.parse(g.dimensions.datetime),
		bytes: Number(g.max?.memoryUsageBytes ?? 0),
		exceeded: Number(g.sum?.exceededMemoryErrors ?? 0)
	})) as { at: number; bytes: number; exceeded: number }[];
}

const mine = (e: Record<string, unknown>) =>
	String(e.name ?? '').startsWith('folio-derived-extent') ||
	String(e.script ?? '').startsWith('folio-derived-extent');

const before = await inventory(api);
const drives: Drive[] = [];
let mainUrl = '';
let noopUrl = '';
const started = Date.now();
try {
	mainUrl = deploy('experiments/derived-extent/wrangler.jsonc', main);
	noopUrl = deploy('experiments/derived-extent/wrangler.noop.jsonc', noop);
	for (let round = 1; round <= ROUNDS; round++) {
		for (const arm of arms) {
			drives.push(await drive(main, mainUrl, arm, round));
			const last = drives.at(-1)!;
			console.log(
				`${arm} round ${round}: ${JSON.stringify({ ...last.body, sha256: undefined })}`
			);
			await sleep(GAP_MS);
		}
		drives.push(await drive(noop, noopUrl, 'idle', round));
		await sleep(GAP_MS);
	}
	await sleep(SETTLE_MS);
	const ended = Date.now();
	const rows = {
		[main]: await meterRows(main, started, ended),
		[noop]: await meterRows(noop, started, ended)
	};
	const readings = drives.map((d) => {
		const overlapping = (rows[d.worker] ?? []).filter(
			(r) => r.at < d.end && r.at + 60_000 > d.start
		);
		return {
			worker: d.worker === main ? 'library' : 'noop',
			arm: d.arm,
			round: d.round,
			pages: d.body.pages,
			sha256: d.body.sha256,
			ms: d.body.ms,
			meterBytes: overlapping.length ? Math.max(...overlapping.map((r) => r.bytes)) : null,
			rows: overlapping.length,
			exceeded: overlapping.reduce((n, r) => n + r.exceeded, 0)
		};
	});
	mkdirSync(new URL('runs/', import.meta.url), { recursive: true });
	const file = new URL(`runs/run-${stamp}.json`, import.meta.url);
	writeFileSync(
		file,
		`${JSON.stringify({ stamp, rounds: ROUNDS, gapMs: GAP_MS, readings }, null, '\t')}\n`
	);
	for (const r of readings)
		console.log(JSON.stringify({ ...r, sha256: String(r.sha256).slice(0, 12) }));
} finally {
	for (const name of [main, noop]) {
		try {
			await retire(api, name, ['Arm']);
		} catch (error) {
			console.log(`retire ${name}: ${String(error).slice(0, 200)}`);
		}
	}
	const after = await inventory(api);
	const diff = inventoryDiff(before, after, mine);
	console.log(JSON.stringify({ inventoryDiff: diff, equal: diff.length === 0 }));
}
