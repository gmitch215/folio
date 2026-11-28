// imported by an adapter's worker; posts memory images to the node sink bound as env.sink
// workerd freezes clocks while code runs, so the host timestamps each post
export function makeSink(env, getTarget) {
	let seq = 0;
	const names = [];
	return {
		// mem and counters are WebAssembly.Memory objects; counters only in profile mode
		async boundary(name, { ops = 0, last = false } = {}) {
			const { mem, counters } = getTarget();
			const q = `seq=${seq}&name=${name}&ops=${ops}`;
			await env.sink.fetch('http://sink/mem?' + q, {
				method: 'POST',
				body: new Uint8Array(mem.buffer)
			});
			if (last && counters) {
				await env.sink.fetch('http://sink/counters?' + q, {
					method: 'POST',
					body: new Uint8Array(counters.buffer)
				});
			}
			names.push(name);
			seq++;
		},
		pages(mem) {
			return mem.buffer.byteLength / 65536;
		}
	};
}

// finds memory 0 and the instrumented counter memory of an instance of a compiled module
export function findMemories(module, imports, instance) {
	const imp = WebAssembly.Module.imports(module).find((i) => i.kind === 'memory');
	let mem = imp ? imports?.[imp.module]?.[imp.name] : null;
	const mems = Object.entries(instance.exports).filter(
		([, v]) => v instanceof WebAssembly.Memory
	);
	if (!mem) mem = (mems.find(([k]) => k === 'memory') ?? mems[0])?.[1];
	const named = mems.find(([k]) => k === '__folio_counters');
	const extra = mems.filter(([, v]) => v !== mem);
	return { mem, counters: (named ?? extra[extra.length - 1])?.[1] ?? null };
}
