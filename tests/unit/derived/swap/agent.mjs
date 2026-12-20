import { parentPort, workerData } from 'node:worker_threads';
import { agentImports } from '../../../../src/derived/swap/agents.ts';

const { bytes, memory, channel, agent, calls } = workerData;
const instance = new WebAssembly.Instance(new WebAssembly.Module(bytes), {
	env: { memory },
	...agentImports(channel, agent)
});
const outcomes = [];
for (const [name, ...args] of calls) {
	try {
		outcomes.push(instance.exports[name](...args));
	} catch (error) {
		outcomes.push(`error: ${error.message}`);
	}
}
parentPort.postMessage(outcomes);
