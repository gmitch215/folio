<?php
require "$argv[3]/common.php";
$data = $argv[1];
$N = ['s' => 200, 'm' => 600][$argv[2]];
require "$data/vendor/autoload.php";

use Michelf\Markdown;
use Michelf\MarkdownExtra;

$extra = new MarkdownExtra();
$plain = new Markdown();
mark('init');

$docs = [];
for ($k = 0; $k < 3; $k++) $docs[] = mdoc(new Lcg(31 + $k), $N);
mark('gen');

foreach ($docs as $k => $d) out("extra$k", $extra->transform($d));
mark('extra');

foreach ($docs as $k => $d) out("plain$k", $plain->transform($d));
out('footnotes', $extra->transform("text[^1] and more[^2]\n\n[^1]: first note\n[^2]: second note\n\nterm\n:   definition\n\n*[HTML]: Hyper Text\nThe HTML spec.\n"));
