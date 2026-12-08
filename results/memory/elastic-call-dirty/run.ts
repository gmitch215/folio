import { program, runArm } from '../../../scripts/research/derived-pager-php.ts';
import { RawPoolStore } from '../../../scripts/research/elastic-pager.ts';

const n = Number(process.argv[2] ?? 100);
const frames = Number(process.argv[3] ?? 512);
const r = await runArm({ name: `${frames} frames raw`, frames, store: () => new RawPoolStore() }, program(n));
console.log(JSON.stringify(r));
