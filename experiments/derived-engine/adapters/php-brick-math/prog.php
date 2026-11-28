<?php
require "$argv[3]/common.php";
$data = $argv[1];
[$F, $P, $D] = ['s' => [600, 900, 300], 'm' => [900, 1500, 500]][$argv[2]];
require "$data/vendor/autoload.php";

use Brick\Math\BigDecimal;
use Brick\Math\BigInteger;
use Brick\Math\BigRational;
use Brick\Math\RoundingMode;

mark('init');

$f = BigInteger::of(1);
for ($i = 2; $i <= $F; $i++) $f = $f->multipliedBy($i);
out('fact', (string) $f);
echo 'digits ', strlen((string) $f), "\n";
mark('factorial');

$r = new Lcg(77);
$a = BigInteger::of(2)->power($P)->minus(1);
$b = BigInteger::of(3)->power(intdiv($P * 2, 3))->plus(7);
out('mul', (string) $a->multipliedBy($b));
[$q, $rem] = $a->multipliedBy($b)->quotientAndRemainder($b);
echo $q->isEqualTo($a) ? 'qok' : 'qbad', ' ', $rem->isZero() ? 'rok' : 'rbad', "\n";
out('gcd', (string) $a->gcd($b));
out('modpow', (string) BigInteger::of(7)->modPow($a->mod(BigInteger::of(1000003)), BigInteger::of(1000003)));
mark('bigint');

$x = BigDecimal::of(2)->sqrt($D, RoundingMode::HalfEven);
out('sqrt2', (string) $x);
$sum = BigDecimal::zero();
for ($i = 1; $i <= 120; $i++) $sum = $sum->plus(BigDecimal::of(1)->dividedBy($i, $D, RoundingMode::HalfEven));
out('harmonic', (string) $sum);
$rat = BigRational::of('0');
for ($i = 1; $i <= 60; $i++) $rat = $rat->plus(BigRational::of('1/' . ($i * ($i + 1))));
echo (string) $rat, "\n";
out('base', BigInteger::of((string) $a->mod(BigInteger::of(10)->power(40)))->toBase(36));
