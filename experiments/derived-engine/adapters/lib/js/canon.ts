// python json.dumps(value, sort_keys=True): ", " and ": " separators, non-ascii escaped as \uXXXX
import { createHash } from 'node:crypto';

const str = (s: string) =>
	JSON.stringify(s).replace(
		/[\u007f-￿]/g,
		(c) => '\\u' + c.charCodeAt(0).toString(16).padStart(4, '0')
	);

export function canon(v: unknown): string {
	if (v === null || v === undefined) return 'null';
	if (typeof v === 'boolean') return v ? 'true' : 'false';
	if (typeof v === 'number' || typeof v === 'bigint') return String(v);
	if (typeof v === 'string') return str(v);
	if (Array.isArray(v)) return '[' + v.map(canon).join(', ') + ']';
	const o = v as Record<string, unknown>;
	return (
		'{' +
		Object.keys(o)
			.sort()
			.map((k) => `${str(k)}: ${canon(o[k])}`)
			.join(', ') +
		'}'
	);
}

export const sha = (text: string) => createHash('sha256').update(text).digest('hex');
