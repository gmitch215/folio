var Decimal = LIB.default || LIB;
var PHASES = ['gen', 'arith', 'transcendental', 'convert'];

function phase_gen() {
	Decimal.set({ precision: P.prec, rounding: Decimal.ROUND_HALF_EVEN });
	emit('prec', Decimal.precision);
}

function phase_arith() {
	var f = new Decimal(1);
	for (var i = 2; i <= P.fact; i++) f = f.times(i);
	emit('fact', f.toFixed(0).length, H(f.toFixed(0)));
	var a = new Decimal(2).pow(P.pow).minus(1);
	var b = new Decimal(3).pow(Math.floor((P.pow * 2) / 3)).plus(7);
	emit('mul', H(a.times(b).toFixed(0)), a.div(b).toSignificantDigits(40).toString());
	var sum = new Decimal(0);
	for (var k = 1; k <= 300; k++) sum = sum.plus(new Decimal(1).div(k));
	emit('harmonic', sum.toString().length, H(sum.toString()));
	emit('mod', a.mod(1000003).toString(), a.sqrt().toFixed(20));
}

function phase_transcendental() {
	var pi = Decimal.acos(-1);
	emit('pi', pi.toString().length, H(pi.toString()));
	emit('e', Decimal.exp(1).toDP(60).toString());
	var acc = [];
	for (var i = 1; i <= 40; i++)
		acc.push(
			Decimal.sin(i).toDP(30).toString() +
				Decimal.ln(i + 1)
					.toDP(30)
					.toString() +
				Decimal.atan(i).toDP(30).toString()
		);
	emit('trig', acc.length, H(acc.join('')));
	emit(
		'root',
		new Decimal(2).cbrt().toDP(80).toString().length,
		new Decimal(10).log(2).toDP(50).toString()
	);
}

function phase_convert() {
	var v = new Decimal(2).pow(P.pow).minus(12345);
	var bases = [2, 8, 16, 32, 36].map(function (b) {
		return v.toBinary && b === 2 ? v.toBinary().length : v.toString(b).length;
	});
	emit('bases', bases.join(','), H(v.toHex()));
	emit(
		'rounding',
		new Decimal('2.5').toDP(0, Decimal.ROUND_HALF_EVEN).toString(),
		new Decimal('-2.5').toDP(0, Decimal.ROUND_HALF_UP).toString(),
		new Decimal('1234.5678').toSD(6).toString(),
		new Decimal('0.000001234').toExponential(3)
	);
}
