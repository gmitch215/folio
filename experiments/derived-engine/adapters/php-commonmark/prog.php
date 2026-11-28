<?php
require "$argv[3]/common.php";
$data = $argv[1];
$N = ['s' => 120, 'm' => 400][$argv[2]];
require "$data/vendor/autoload.php";

use League\CommonMark\Environment\Environment;
use League\CommonMark\Extension\CommonMark\CommonMarkCoreExtension;
use League\CommonMark\Extension\GithubFlavoredMarkdownExtension;
use League\CommonMark\Extension\Table\TableExtension;
use League\CommonMark\MarkdownConverter;
use League\CommonMark\Parser\MarkdownParser;

$env = new Environment(['html_input' => 'escape', 'allow_unsafe_links' => false]);
$env->addExtension(new CommonMarkCoreExtension());
$env->addExtension(new GithubFlavoredMarkdownExtension());
$conv = new MarkdownConverter($env);
mark('init');

$docs = [];
for ($k = 0; $k < 3; $k++) $docs[] = mdoc(new Lcg(5 + $k), $N);
mark('gen');

foreach ($docs as $k => $d) out("html$k", $conv->convert($d)->getContent());
mark('render');

$parser = new MarkdownParser($env);
$nodes = 0;
foreach ($docs as $d) {
	$w = $parser->parse($d)->walker();
	while ($e = $w->next()) if ($e->isEntering()) $nodes++;
}
echo "nodes $nodes\n";
