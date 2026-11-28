// gmux workload: a BusyBox shell script run in the guest on the gmux machine in node
import { createHash } from 'node:crypto';
import { readFileSync } from 'node:fs';
import { Capture } from '/a/lib/js/capture.ts';

const here = new URL('.', import.meta.url).pathname;
const data = '/d/gmux-shell';
const kernel = `${data}/kernel`;
const cap = await Capture.fromArgs({
	adapter: 'gmux-shell',
	family: 'gmux',
	domain: 'userland',
	provenance: 'production',
	modulePath: `${kernel}/vmlinux.wasm`,
	shipModule: true,
	notes: "gmux's machine (src/worker/machine, as tests/suites/coreutils-gmux.ts drives it) booting the kernel and running a BusyBox sh script with pipes, files, a fork and sha256sum; the golden is dash on paisley-park running the same script"
});
const { Machine } = await import(`${data}/src/worker/machine/machine.ts`);
const { appendCpio } = await import(`${data}/scripts/wasm/cpio-append.ts`);

const manifest = JSON.parse(readFileSync(`${kernel}/manifest.json`, 'utf8'));
const initrd = '/tmp/gmux-shell-initrd.cpio';
appendCpio(`${kernel}/initramfs.bin`, initrd, [`/gmux-script.sh=${here}script.sh`]);

const CMD = 'sh /gmux-script.sh > /out.txt 2>&1; cat /out.txt; echo END-$((40+2))';
let output = '';
let typed = false;
let booted = false;
const started = Date.now();
const machine = new Machine({
	vmlinux: new WebAssembly.Module(readFileSync(cap.meta.modulePath)),
	initrd: new Uint8Array(readFileSync(initrd)),
	cmdline: 'maxcpus=3 root=/dev/ram0 rootfstype=ramfs init=/init console=hvc console=ttyS0',
	registry: new Map([
		[manifest.busybox, new WebAssembly.Module(readFileSync(`${kernel}/busybox.wasm`))],
		[manifest.katybug, new WebAssembly.Module(readFileSync(`${kernel}/katybug.wasm`))]
	]),
	maximumPages: Number(process.env.PAGES ?? 2400),
	sha256: (b) => createHash('sha256').update(b).digest('hex'),
	sharedKernel: true,
	write: (text) => {
		output += text;
		if (!typed && output.includes('# ')) {
			typed = true;
			machine.type(`${CMD}\n`);
		}
	}
});
await machine.run(
	() => {
		if (!booted && output.includes('# ')) {
			booted = true;
			cap.boundary('booted');
		}
		if (Date.now() - started > 900_000)
			throw new Error('gmux run past 900 s:\n' + output.slice(-2000));
		return output.includes('END-42');
	},
	(ms) => new Promise((r) => setTimeout(r, Math.min(ms, 50)))
);

const text = output.replace(/\r\n/g, '\n');
const m = /^BEGIN-OUT\n([\s\S]*?^FINISH\n)/m.exec(text);
const result = m ? m[0] : 'no BEGIN-OUT..FINISH block in the console output\n';
cap.boundary('done');
const correctness = cap.compare(
	result,
	here,
	'the guest script output equals dash running the same script on paisley-park, byte for byte',
	'txt'
);
cap.finish({ correctness, metrics: { input_bytes: 0, ops: 0 } });
