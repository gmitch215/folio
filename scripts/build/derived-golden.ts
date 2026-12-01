import { writeFileSync } from 'node:fs';
import { createPageCodec, frameMember } from '../../src/derived/codec.ts';
import { corpus } from '../../tests/unit/derived/corpus.ts';

// Freezes the v1 frames of the first corpus cases. Run it only against a build whose codec is the
// frozen v1 catalog; the fixture then pins what every later encoder must still decode.
const count = 300;
const out = new URL('../../tests/unit/derived/golden-v1.json', import.meta.url);

const codec = createPageCodec();
const decoded = new Uint8Array(4096);
const cases = corpus(count).map((c) => {
	const frame = codec.encode(c.page, { index: c.index, parent: c.parent, module: c.module });
	codec.decode(frame, decoded, { index: c.index, parent: c.parent, module: c.module });
	if (Buffer.compare(Buffer.from(decoded), Buffer.from(c.page)) !== 0)
		throw new Error(`case ${c.id} did not round-trip`);
	return {
		id: c.id,
		kind: c.kind,
		member: frameMember(frame),
		frame: Buffer.from(frame).toString('base64')
	};
});

const members: Record<string, number> = {};
for (const c of cases) {
	const key = c.member ?? 'unknown';
	members[key] = (members[key] ?? 0) + 1;
}
console.log(JSON.stringify({ cases: cases.length, members }));

writeFileSync(
	out,
	`${JSON.stringify({ build: 'v1 catalog, Homebrew clang 23.1.0, src/derived/codec-module.ts at 392281 bytes', cases }, null, '\t')}\n`
);
