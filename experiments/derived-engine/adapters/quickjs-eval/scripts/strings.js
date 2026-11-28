let x = 5;
const words = [];
for (let i = 0; i < %N%; i++) {
	x = (Math.imul(x, 1664525) + 1013904223) >>> 0;
	words.push('w' + (x >>> 20).toString(36) + 'ab'.repeat((x >>> 8) % 3));
}
const text = words.join(' ');
let h = 2166136261;
for (let i = 0; i < text.length; i++) h = Math.imul(h ^ text.charCodeAt(i), 16777619) >>> 0;
const m = text.match(/ab+/g);
const parts = text.split(' ');
text.length + '|' + h + '|' + (m ? m.length : 0) + '|' + parts.length + '|' + text.toUpperCase().indexOf('WAB');
