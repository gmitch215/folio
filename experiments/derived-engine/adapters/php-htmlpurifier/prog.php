<?php
require "$argv[3]/common.php";
$data = $argv[1];
$N = ['s' => 700, 'm' => 2000][$argv[2]];
require "$data/vendor/autoload.php";

$cfg = HTMLPurifier_Config::createDefault();
$cfg->set('Cache.DefinitionImpl', null);
$cfg->set('Core.Encoding', 'UTF-8');
$cfg->set('HTML.Doctype', 'XHTML 1.0 Transitional');
$cfg->set('AutoFormat.AutoParagraph', true);
$cfg->set('AutoFormat.Linkify', true);
$cfg->set('URI.DisableExternalResources', true);
$pur = new HTMLPurifier($cfg);
mark('init');

function dirty(Lcg $r, $n) {
	$o = [];
	for ($i = 0; $i < $n; $i++) {
		$o[] = '<div onclick="evil()" style="color:red;position:absolute"><p class="x">' . paragraph($r, 2) . ' <script>alert(' . $i . ')</script><b>bold <i>both</b> italic</i>'
			. ' <a href="javascript:bad()">bad</a> <a href="http://example.com/' . $i . '" target="_blank">good</a> <img src="x.png" onerror="y()"> <font size=3>f</font>'
			. '<table><tr><td>' . words($r, 2) . '</table><ul><li>' . words($r, 2) . '<li>' . words($r, 2) . '</ul> visit http://example.org/p' . $i . ' now</div>';
	}
	return $o;
}
$items = dirty(new Lcg(8), $N);
mark('gen');

$c = [];
foreach ($items as $it) $c[] = $pur->purify($it);
out('clean', implode("\n", $c));
mark('purify');

$cfg2 = HTMLPurifier_Config::createDefault();
$cfg2->set('Cache.DefinitionImpl', null);
$cfg2->set('HTML.Allowed', 'p,b,i,a[href]');
$p2 = new HTMLPurifier($cfg2);
$c2 = [];
foreach (array_slice($items, 0, 150) as $it) $c2[] = $p2->purify($it);
out('strict', implode("\n", $c2));
