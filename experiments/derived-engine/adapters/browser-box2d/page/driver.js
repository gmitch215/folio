import entry from '/app/dist/es/entry.js';

const f = globalThis.folio;
const size = new URLSearchParams(location.search).get('size') ?? 's';
const N = { s: 200, m: 800, l: 2000 }[size];
const STEPS = { s: 2400, m: 4800, l: 9600 }[size];
const EVERY = 400;
const CHECK =
	'every body position is finite and above the ground; the output lists each body position and angle';

let seed = 12345;
const rnd = () => {
	seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
	return seed / 4294967296;
};

try {
	const B = await entry();
	await f.boundary('init');
	const world = new B.b2World(new B.b2Vec2(0, -10));
	const gd = new B.b2BodyDef();
	gd.set_position(new B.b2Vec2(0, -1));
	const ground = world.CreateBody(gd);
	const rows = 10;
	const cols = N / rows;
	const gs = new B.b2PolygonShape();
	gs.SetAsBox(Math.max(60, cols * 3 + 60), 1);
	ground.CreateFixture(gs, 0);

	const bodies = [];
	for (let i = 0; i < N; i++) {
		const d = new B.b2BodyDef();
		d.set_type(B.b2_dynamicBody);
		d.set_position(
			new B.b2Vec2(
				-(cols * 3) / 2 + (i % cols) * 3 + 0.2 * rnd(),
				2 + Math.floor(i / cols) * 2
			)
		);
		d.set_angle(rnd() * 3);
		const b = world.CreateBody(d);
		const s = new B.b2PolygonShape();
		s.SetAsBox(0.25 + rnd() * 0.5, 0.25 + rnd() * 0.5);
		b.CreateFixture(s, 1);
		bodies.push(b);
	}
	await f.boundary('spawn');

	for (let step = 1; step <= STEPS; step++) {
		world.Step(1 / 60, 8, 3);
		if (step % EVERY === 0)
			await f.boundary(`st${String(step).padStart(4, '0')}`, { ops: step });
	}

	let ok = true;
	const lines = bodies.map((b, i) => {
		const p = b.GetPosition();
		const x = p.get_x();
		const y = p.get_y();
		const a = b.GetAngle();
		ok &&= Number.isFinite(x) && Number.isFinite(y) && Number.isFinite(a) && y > -0.5;
		return `${i} ${x.toFixed(9)} ${y.toFixed(9)} ${a.toFixed(9)}`;
	});
	await f.output('txt', new TextEncoder().encode(lines.join('\n') + '\n'));
	await f.done({ ok, check: CHECK, metrics: { input_bytes: 0, bodies: N } });
} catch (e) {
	console.error(String(e?.stack ?? e));
	await f.done({ ok: false, check: CHECK, metrics: {} });
}
