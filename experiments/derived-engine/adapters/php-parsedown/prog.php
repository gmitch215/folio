<?php
require "$argv[3]/common.php";
$data = $argv[1];
$N = ['s' => 250, 'm' => 800][$argv[2]];
require "$data/vendor/autoload.php";

$pd = new Parsedown();
$pd->setSafeMode(true);
mark('init');

$docs = [];
for ($k = 0; $k < 4; $k++) $docs[] = mdoc(new Lcg(21 + $k), $N);
mark('gen');

foreach ($docs as $k => $d) out("html$k", $pd->text($d));
mark('render');

$pd->setBreaksEnabled(true);
$pd->setMarkupEscaped(true);
$total = 0;
foreach ($docs as $d) {
	foreach (explode("\n\n", $d) as $block) $total += strlen($pd->line($block));
}
echo "inline $total\n";
out('lines', $pd->text("# T\n\nsome *text* <b>raw</b> http://example.com\n\n| a | b |\n|---|---|\n| 1 | 2 |\n"));
