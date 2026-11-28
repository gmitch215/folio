<?php
require "$argv[3]/common.php";
$data = $argv[1];
$N = ['s' => 1200, 'm' => 4000][$argv[2]];
require "$data/vendor/autoload.php";

use Masterminds\HTML5;

$h5 = new HTML5(['disable_html_ns' => true]);
mark('init');

function page(Lcg $r, $n) {
	$o = ['<!DOCTYPE html><html><head><meta charset="utf-8"><title>' . words($r, 3) . '</title><style>p{color:red}</style></head><body>'];
	for ($i = 0; $i < $n; $i++) {
		$o[] = '<div class="c' . ($i % 5) . '" id="d' . $i . '"><h2>' . words($r, 3) . '</h2><p>' . paragraph($r, 2) . ' <a href="/x/' . $i . '?q=1&amp;r=2">link</a> <em>' . words($r, 2) . '</em></p>'
			. '<ul><li>' . words($r, 2) . '<li>' . words($r, 2) . '</ul><table><tr><td>' . $r->next() % 100 . '<td>' . words($r, 1) . '</table><br><img src="i' . $i . '.png" alt="a &lt; b"></div>';
	}
	$o[] = '</body></html>';
	return implode("\n", $o);
}
$pages = [page(new Lcg(1), $N), page(new Lcg(2), $N)];
mark('gen');

$docs = [];
foreach ($pages as $p) $docs[] = $h5->loadHTML($p);
mark('parse');

foreach ($docs as $k => $d) {
	$tags = [];
	foreach ($d->getElementsByTagName('*') as $e) $tags[$e->nodeName] = ($tags[$e->nodeName] ?? 0) + 1;
	ksort($tags);
	out("tags$k", $tags);
	out("html$k", $h5->saveHTML($d));
}
mark('serialize');

$frag = $h5->loadHTMLFragment('<p>one<p>two <b>bold<i>both</b>italic</i> <table><td>x</table>');
out('frag', $h5->saveHTML($frag));
echo count($h5->getErrors()), "\n";
