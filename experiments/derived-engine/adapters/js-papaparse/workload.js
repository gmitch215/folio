var Papa = LIB;
var PHASES = ['gen', 'parse', 'unparse', 'options'];
var CSV, ROWS;

function q(s) {
	return '"' + s.replace(/"/g, '""') + '"';
}

function phase_gen() {
	var rows = tree(lcg(3), P.n);
	var o = ['id,name,price,tags,first,last,age,active'];
	rows.forEach(function (r) {
		o.push(
			[
				r.id,
				q(r.name),
				r.price,
				q(r.tags.join(';')),
				r.owner.first,
				q(r.owner.last + ', "x"'),
				r.owner.age,
				r.active
			].join(',')
		);
	});
	CSV = o.join('\r\n') + '\r\n';
	emit('csv', CSV.length, H(CSV));
}

function phase_parse() {
	var res = Papa.parse(CSV, { header: true, dynamicTyping: true, skipEmptyLines: true });
	ROWS = res.data;
	emit('parse', ROWS.length, res.errors.length, res.meta.fields.join('|'), H(canon(ROWS)));
	var sum = 0;
	ROWS.forEach(function (r) {
		sum += r.price;
	});
	emit('sum', sum, ROWS[0].name, ROWS[ROWS.length - 1].last);
}

function phase_unparse() {
	var out = Papa.unparse(ROWS, { quotes: false, header: true });
	emit('unparse', out.length, H(out));
	var arr = Papa.parse(out, { skipEmptyLines: true }).data;
	emit('again', arr.length, arr[0].length);
}

function phase_options() {
	var res = Papa.parse('a;b;c\n1;2;3\n4;5;6\n', { delimiter: ';' });
	emit('delim', canon(res.data));
	var n = 0;
	Papa.parse(CSV, {
		step: function (r) {
			n += r.data.length;
		}
	});
	emit('step', n);
	var auto = Papa.parse('x\ty\n1\t2\n');
	emit('auto', auto.meta.delimiter === '\t', canon(auto.data));
}
