let x = 99;
const a = [];
for (let i = 0; i < %N%; i++) { x = (Math.imul(x, 1664525) + 1013904223) >>> 0; a.push(x >>> 8); }
a.sort((p, q) => p - q);
let s = 0;
for (let i = 0; i < a.length; i += 1000) s = (s + a[i]) % 1000000007;
a.slice(0, 5).join(',') + '|' + s + '|' + a[a.length - 1];
