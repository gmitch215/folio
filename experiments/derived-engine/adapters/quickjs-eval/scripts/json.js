let x = 17;
const rnd = () => { x = (Math.imul(x, 1664525) + 1013904223) >>> 0; return x >>> 8; };
const items = [];
for (let i = 0; i < %N% / 4; i++) items.push({ id: i, name: 'n' + rnd() % 1000, tags: [rnd() % 10, rnd() % 10], nested: { v: rnd() % 100, ok: i % 3 === 0 } });
const text = JSON.stringify(items);
const back = JSON.parse(text);
let total = 0;
for (const it of back) total += it.nested.v + it.tags[0] + (it.nested.ok ? 1 : 0);
text.length + '|' + back.length + '|' + total;
