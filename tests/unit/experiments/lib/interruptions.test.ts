import { expect, test } from 'vitest';
import { interrupted, served } from '../../../../experiments/lib/interruptions.ts';

const sequence = (...answers: [number, string][]) => {
	const sent: string[] = [];
	const request = async () => {
		const [status, body] = answers[Math.min(sent.length, answers.length - 1)]!;
		sent.push(body);
		return new Response(body, { status });
	};
	return { sent, request };
};

test('served repeats only the answers that never reached the worker', async () => {
	const page = '<html><title>Script not found | x.workers.dev | Cloudflare</title></html>';
	const late = sequence([404, 'error code: 1042'], [500, page], [200, '{"passed":true}']);
	expect((await served(late.request, 0)).body).toBe('{"passed":true}');
	expect(late.sent.length).toBe(3);

	const thrown = sequence([500, '<title>Worker threw exception | x</title>']);
	expect((await served(thrown.request, 0)).response.status).toBe(500);
	expect(thrown.sent.length).toBe(1);

	const missing = sequence([500, page]);
	expect((await served(missing.request, 0)).body).toBe(page);
	expect(missing.sent.length).toBe(20);
});

test('interrupted recognizes a replaced object and leaves probe failures alone', () => {
	for (const text of [
		'Error: internal error; reference = 2vv38nrcd4ucljmo0nlrs5s1',
		'Unexpected fallback: ["lane unavailable; native fallback: Durable Object reset because its code was updated."]',
		'This script has been upgraded. Please send a new request to connect to the new version.',
		'Unexpected fallback: ["lane unavailable; native fallback: Lane socket closed"]'
	])
		expect(interrupted(text)).toBe(true);
	for (const text of [
		'Memory differs at 1024',
		'Scalar result differs',
		'Automatic extraction missing',
		'Unexpected fallback: ["lane unavailable; native fallback: Lane timeout"]',
		''
	])
		expect(interrupted(text)).toBe(false);
});
