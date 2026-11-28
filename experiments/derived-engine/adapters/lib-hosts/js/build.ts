// builds the script every l11 javascript arm evaluates: params, prelude, the library wrapped so that both
// commonjs and umd files hand back their exports, then the workload
import { readFileSync } from 'node:fs';

export function buildScript({ lib, prelude, workload, params }) {
	return (
		`var P = ${JSON.stringify(params)};\n${readFileSync(prelude, 'utf8')}\n` +
		`var LIB = (function () { var module = { exports: {} }; var exports = module.exports; var require = function (n) { throw new Error('require ' + n); };\n${readFileSync(lib, 'utf8')}\n;return module.exports; }).call(globalThis);\n` +
		readFileSync(workload, 'utf8')
	);
}
