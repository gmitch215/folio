import { Graphviz } from '/app/dist/index.js';

const f = globalThis.folio;
const size = new URLSearchParams(location.search).get('size') ?? 's';
const GRAPHS = { s: 20, m: 100, l: 400 }[size];
const NODES = 60;
const EDGES = 120;
const CHECK =
	'every SVG has one node element per graph node; the output lists each graph node count and svg sha256';

let seed = 4242;
const rnd = () => {
	seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
	return seed / 4294967296;
};

try {
	const gv = await Graphviz.load();
	await f.boundary('init');
	let ok = true;
	const lines = [];
	for (let g = 0; g < GRAPHS; g++) {
		const decl = Array.from({ length: NODES }, (_, i) => `n${i};`).join(' ');
		const edges = Array.from(
			{ length: EDGES },
			() => `n${Math.floor(rnd() * NODES)} -> n${Math.floor(rnd() * NODES)};`
		);
		const src = `digraph g${g} { ${decl}\n${edges.join('\n')}\n}\n`;
		const svg = gv.dot(src, 'svg');
		const nodes = (svg.match(/class="node"/g) ?? []).length;
		ok &&= nodes === NODES && svg.includes('<svg');
		lines.push(
			`graph${g} nodes ${nodes} svg ${svg.length} ${await f.sha(new TextEncoder().encode(svg))}`
		);
		if ((g + 1) % 5 === 0)
			await f.boundary(`g${String(g + 1).padStart(3, '0')}`, { ops: g + 1 });
	}
	await f.output('txt', new TextEncoder().encode(lines.join('\n') + '\n'));
	await f.done({ ok, check: CHECK, metrics: { input_bytes: GRAPHS * EDGES * 12 } });
} catch (e) {
	console.error(String(e?.stack ?? e));
	await f.done({ ok: false, check: CHECK, metrics: {} });
}
