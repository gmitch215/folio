// on the Mac: node mkadapter.ts [--pyodide] <id> '<json fields>' writes <id>/adapter.json (sha256 is
// filled by verify_adapter.ts --fix on paisley-park); fields override the defaults below
import { writeFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

let args = process.argv.slice(2);
const py = args[0] === '--pyodide';
if (py) args = args.slice(1);
const root = join(dirname(fileURLToPath(import.meta.url)), '..', '..');
const id = args[0];
const a: Record<string, unknown> = {
	id,
	family: '',
	domain: '',
	provenance: 'npm',
	host: 'node',
	module: { sha256: '0'.repeat(64), path: '' },
	sizes: {},
	boundaries: [],
	check: '',
	expected_q: 4,
	profile: true,
	notes: ''
};
if (py) {
	Object.assign(a, {
		provenance: 'pyodide',
		host: 'pyodide',
		module: { sha256: '0'.repeat(64), path: '/opt/folio/pyodide/pyodide.asm.wasm' }
	});
}
Object.assign(a, JSON.parse(args[1]));
writeFileSync(join(root, id, 'adapter.json'), JSON.stringify(a, null, '\t') + '\n');
