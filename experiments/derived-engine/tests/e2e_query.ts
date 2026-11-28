#!/usr/bin/env node
// queries for tests/e2e_pipeline.sh and tests/e2e_daemon.sh: fields of `derived status --json` on
// stdin, and read-only report queries over ROOT/state/engine.db
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { DatabaseSync } from 'node:sqlite';

interface Stage {
	name: string;
	pending?: number;
	running?: number;
	[field: string]: unknown;
}

interface Status {
	stages: Stage[];
	daemon: { alive: boolean; heartbeat_age_s: number };
}

const num = (v: unknown): number => Number(v ?? 0);
const tuple = (r: unknown[]): string => `(${r.join(', ')})`;

function status(): Status {
	return JSON.parse(readFileSync(0, 'utf8')) as Status;
}

function open(root: string): DatabaseSync {
	return new DatabaseSync(join(root, 'state', 'engine.db'), { readOnly: true });
}

function scalar(db: DatabaseSync, sql: string): unknown {
	return Object.values(db.prepare(sql).get() ?? {})[0];
}

function rows(db: DatabaseSync, sql: string): unknown[][] {
	return db
		.prepare(sql)
		.all()
		.map((r) => Object.values(r));
}

function instantiate(root: string): void {
	const db = open(root);
	console.log('binaries parsed:', scalar(db, 'select count(*) from binaries where parse_ok=1'));
	console.log(
		'init snapshots:',
		scalar(db, 'select count(*) from snapshots where ladder=4'),
		'priced:',
		scalar(db, `select count(*) from snapshots where ladder=4 and status='priced'`)
	);
	console.log(
		'ladder roots with an init parent:',
		scalar(
			db,
			'select count(*) from snapshots s join snapshots p on p.id=s.parent where p.ladder=4 and s.ladder in (0,1,2)'
		)
	);
	console.log(
		'dyn snapshots:',
		scalar(db, 'select count(*) from snapshots where ladder in (0,1,2)')
	);
	console.log(
		'init pages priced:',
		scalar(
			db,
			`select coalesce(sum(json_extract(ss.json, '$.pages')),0) from snap_stats ss join snapshots s on s.id=ss.snapshot where s.ladder=4`
		)
	);
	console.log(
		'price jobs failed:',
		scalar(db, `select count(*) from jobs where stage='price' and status='failed'`)
	);
}

function quality(root: string): void {
	const db = open(root);
	console.log(
		'runs by q (q, runs, stdout bytes, stderr bytes, min pages, max pages, min env, max env):'
	);
	for (const r of rows(
		db,
		'select q, count(*), sum(stdout_bytes), sum(stderr_bytes), min(pages_changed), max(pages_changed), min(env_mask), max(env_mask) from runs_dyn group by q order by q'
	)) {
		console.log('  ', tuple(r));
	}
	const byQ = rows(db, 'select coalesce(q,0), count(*) from binaries group by 1 order by 1');
	console.log('binaries by q:', `[${byQ.map(tuple).join(', ')}]`);
	console.log('runs with no q recorded:', scalar(db, 'select count(*) from runs_dyn where q=0'));
}

const [cmd, ...args] = process.argv.slice(2);
const stageNamed = (d: Status, name: string): Stage | undefined =>
	d.stages.find((s) => s.name === name);

switch (cmd) {
	case 'busy': {
		const d = status();
		let n = 0;
		for (const s of d.stages) {
			if (s.name === 'upload' || s.name === 'testsleep') continue;
			n += num(s.pending) + num(s.running);
		}
		console.log(n);
		break;
	}
	case 'progress': {
		const d = status();
		console.log(
			d.stages
				.filter((s) => ['static', 'dyn', 'price', 'snappack'].includes(s.name))
				.map((s) => `${s.name}=${num(s.pending)}/${num(s.running)}`)
				.join(' ')
		);
		break;
	}
	case 'stage': {
		const [name, field] = args;
		console.log(String(stageNamed(status(), name)?.[field] ?? ''));
		break;
	}
	case 'daemon-alive':
		console.log(status().daemon.alive ? 1 : 0);
		break;
	case 'heartbeat-ok': {
		const age = status().daemon.heartbeat_age_s;
		console.log(0 <= age && age < 12 ? 1 : 0);
		break;
	}
	case 'instantiate':
		instantiate(args[0]);
		break;
	case 'quality':
		quality(args[0]);
		break;
	default:
		process.stderr.write(
			'usage: e2e_query.ts busy | progress | stage NAME FIELD | daemon-alive | heartbeat-ok | instantiate ROOT | quality ROOT\n'
		);
		process.exitCode = 2;
}
