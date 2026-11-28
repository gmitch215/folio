// node --import preload for nowaset adapters: the first process that instantiates the target module
// claims the capture (FOLIO_NOWASET json) and writes its manifest at exit. Claiming at instantiation,
// not at process start, keeps test launchers (mocha 5 forks _mocha) from taking the capture.
import { readFileSync, writeFileSync } from 'node:fs';
import vm from 'node:vm';
import { isMainThread, threadId } from 'node:worker_threads';
import { Capture } from './capture.ts';

const raw = process.env.FOLIO_NOWASET;
if (raw) start(JSON.parse(raw));

function start(cfg) {
	// jest runs tests in a vm context whose WebAssembly is its own builtin; give it the hooked one
	const createContext = vm.createContext;
	vm.createContext = function (obj, ...rest) {
		const ctx = obj ?? {};
		if (!('WebAssembly' in ctx)) ctx.WebAssembly = globalThis.WebAssembly;
		return createContext.call(this, ctx, ...rest);
	};
	const cap = new Capture({
		adapter: cfg.adapter,
		family: cfg.family,
		domain: cfg.domain,
		provenance: 'npm',
		modulePath: cfg.modulePath,
		sha256: cfg.sha256,
		size: cfg.size,
		out: cfg.out,
		shipModule: true,
		identity: cfg.identity
	});
	const id = `${isMainThread ? 'm' : 'w'}${process.pid}.${threadId}`;
	const mine = () => {
		try {
			return readFileSync(cfg.claim, 'utf8') === id;
		} catch {
			return false;
		}
	};
	let owner = false;
	const claim = () => {
		if (owner) return mine();
		if (!cap.target) return false;
		try {
			writeFileSync(cfg.claim, id, { flag: 'wx' });
			owner = true;
		} catch {
			// held by another thread or process; a main thread takes over from a worker thread, which
			// ends without its exit handler when the main thread calls process.exit (camaro's pool)
			try {
				if (isMainThread && readFileSync(cfg.claim, 'utf8').startsWith('w')) {
					writeFileSync(cfg.claim, id);
					owner = true;
				}
			} catch {
				// the claim vanished or cannot be read
			}
		}
		return owner;
	};
	let seen = false;
	const poll = setInterval(() => {
		if (!seen && claim()) {
			seen = true;
			cap.boundary('instantiate');
		}
	}, 20);
	poll.unref();
	process.on('exit', () => {
		clearInterval(poll);
		if (!claim()) return;
		if (!seen) cap.boundary('instantiate');
		cap.boundary('done', { last: true });
		cap.finish({
			correctness: {
				ok: false,
				check: cfg.check,
				compare: 'sha256',
				output: 'out/result.txt',
				golden: cfg.golden
			},
			metrics: { input_bytes: 0, ops: 0 }
		});
	});
}
