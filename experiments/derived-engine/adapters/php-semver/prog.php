<?php
require "$argv[3]/common.php";
$data = $argv[1];
$N = ['s' => 12000, 'm' => 40000][$argv[2]];
require "$data/vendor/autoload.php";

use Composer\Semver\Comparator;
use Composer\Semver\Semver;
use Composer\Semver\VersionParser;

$vp = new VersionParser();
mark('init');

$r = new Lcg(61);
$versions = [];
for ($i = 0; $i < $N; $i++) {
	$v = ($r->next() % 6) . '.' . ($r->next() % 30) . '.' . ($r->next() % 50);
	if ($r->next() % 5 == 0) $v .= ['-beta1', '-rc2', '-alpha.3', '-dev', 'p1'][$r->next() % 5];
	$versions[] = $v;
}
mark('gen');

$norm = array_map(fn ($v) => $vp->normalize($v), $versions);
out('normalized', $norm);
mark('normalize');

$sorted = Semver::sort($versions);
out('sorted', $sorted);
$rsorted = Semver::rsort($versions);
echo $sorted[0], ' ', $rsorted[0], "\n";
mark('sort');

$cons = ['^1.2', '~2.3.4', '>=3.0 <4.0', '1.x', '2.* || 4.1.*', '!=1.5.0 >=1.0', '^0.5', '<2.0.0-rc1', '3.1.0 - 4.2.0'];
$res = [];
foreach ($cons as $c) $res[$c] = count(Semver::satisfiedBy($versions, $c));
ksort($res);
out('satisfied', $res);
$cmp = 0;
for ($i = 1; $i < 3000 && $i < $N; $i++) {
	if (Comparator::greaterThan($versions[$i], $versions[$i - 1])) $cmp++;
	if (Comparator::equalTo($versions[$i], $versions[$i - 1])) $cmp += 1000;
}
echo "cmp $cmp\n";
