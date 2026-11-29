import { Miniflare, convertV4MiniflareOptions } from 'miniflare';
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { afterAll, beforeAll, test } from 'vitest';
import { bundleModules } from '../../../experiments/lib/bundle.ts';
import { wranglerPath } from '../../../experiments/lib/cloudflare.ts';
import { initialImage, mutate } from './program.ts';

const repository = fileURLToPath(new URL('../../../', import.meta.url));

interface Step {
	epoch: number;
	instance: string;
	restored: boolean;
	sha: string;
	derivedBytes: number;
	derivedRows: number;
	plainBytes: number;
	stats: { compactions: number };
}

function reference(epochs: number): string[] {
	const bytes = initialImage();
	const out: string[] = [];
	for (let epoch = 1; epoch <= epochs; epoch++) {
		mutate(bytes, epoch);
		out.push(createHash('sha256').update(bytes).digest('hex'));
	}
	return out;
}

function bundleWorker(): string {
	const outdir = mkdtempSync(join(tmpdir(), 'folio-derived-bundle-'));
	execFileSync(
		process.execPath,
		[
			wranglerPath(),
			'deploy',
			'--dry-run',
			'--name',
			'derived-test',
			'--outdir',
			outdir,
			'--compatibility-date',
			'2026-10-20',
			'tests/integration/derived/derived.worker.ts'
		],
		{ cwd: repository, env: { ...process.env, WRANGLER_SEND_METRICS: 'false' }, stdio: 'pipe' }
	);
	return outdir;
}

let bundle: string;
let mf: Miniflare;

beforeAll(async () => {
	bundle = bundleWorker();
	mf = new Miniflare(
		convertV4MiniflareOptions({
			workers: [
				{
					name: 'derived',
					...bundleModules(bundle),
					compatibilityDate: '2026-10-20',
					durableObjects: { STORE: { className: 'Store', useSQLite: true } }
				}
			]
		})
	);
}, 120000);

afterAll(async () => {
	await mf?.dispose();
	if (bundle) rmSync(bundle, { recursive: true, force: true });
});

const call = (path: string) => mf.dispatchFetch(`http://derived.local${path}`);

test('derived checkpoints in a SQLite Durable Object restore exactly across forced aborts', async () => {
	const epochs = 14;
	const expected = reference(epochs);
	const steps: Step[] = [];
	for (let epoch = 1; epoch <= epochs; epoch++) {
		const response = await call(`/step?run=main&epoch=${epoch}`);
		assert.equal(response.status, 200, `epoch ${epoch}`);
		steps.push((await response.json()) as Step);
		if (epoch === 4 || epoch === 9) await call('/abort?run=main').catch(() => undefined);
	}
	assert.deepEqual(
		steps.map((s) => s.sha),
		expected
	);
	assert.equal(new Set(steps.map((s) => s.instance)).size, 3);
	assert.deepEqual(
		steps.filter((s) => s.restored).map((s) => s.epoch),
		[5, 6, 7, 8, 9, 10, 11, 12, 13, 14].filter((e) => e >= 5)
	);
	const last = steps.at(-1)!;
	assert.ok(
		last.derivedBytes * 5 < last.plainBytes,
		`${last.derivedBytes} against ${last.plainBytes}`
	);
});
