import { expect, test } from 'vitest';
import { interrupted } from '../../../../experiments/lib/interruptions.ts';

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
