<?php
require "$argv[3]/common.php";
$data = $argv[1];
[$N, $K] = ['s' => [500, 8], 'm' => [1200, 12]][$argv[2]];
require "$data/vendor/autoload.php";

use SebastianBergmann\Diff\Differ;
use SebastianBergmann\Diff\Output\StrictUnifiedDiffOutputBuilder;
use SebastianBergmann\Diff\Output\UnifiedDiffOutputBuilder;
use SebastianBergmann\Diff\Parser;

$differ = new Differ(new UnifiedDiffOutputBuilder("--- a\n+++ b\n"));
mark('init');

$r = new Lcg(51);
$base = [];
for ($i = 0; $i < $N; $i++) $base[] = sentence($r);
$variants = [];
for ($k = 0; $k < $K; $k++) {
	$v = $base;
	for ($e = 0; $e < intdiv($N, 10); $e++) {
		$p = $r->next() % count($v);
		switch ($r->next() % 3) {
			case 0: array_splice($v, $p, 1); break;
			case 1: array_splice($v, $p, 0, [sentence($r)]); break;
			default: $v[$p] = sentence($r);
		}
	}
	$variants[] = implode("\n", $v) . "\n";
}
$baseText = implode("\n", $base) . "\n";
mark('gen');

$diffs = [];
foreach ($variants as $v) $diffs[] = $differ->diff($baseText, $v);
out('unified', implode("\n", $diffs));
mark('diff');

$parser = new Parser();
$files = 0;
$chunks = 0;
foreach ($diffs as $d) foreach ($parser->parse($d) as $f) { $files++; $chunks += count($f->chunks()); }
echo "parsed $files $chunks\n";
$strict = new Differ(new StrictUnifiedDiffOutputBuilder(['collapseRanges' => true, 'commonLineThreshold' => 2, 'contextLines' => 1, 'fromFile' => 'a', 'toFile' => 'b']));
out('strict', $strict->diff($baseText, $variants[0]));
out('array', $differ->diffToArray($baseText, $variants[1]));
