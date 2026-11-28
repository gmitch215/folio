<?php
require "$argv[3]/common.php";
$data = $argv[1];
$N = ['s' => 2000, 'm' => 6000][$argv[2]];
require "$data/vendor/autoload.php";

$tmp = '/tmp/l11-smarty-' . $argv[2];
@mkdir($tmp);
$sm = new \Smarty\Smarty();
$sm->setCompileDir($tmp);
$sm->setCaching(\Smarty\Smarty::CACHING_OFF);
$sm->setEscapeHtml(true);
mark('init');

$rows = tree(new Lcg(23), $N);
mark('gen');

$list = "<h1>{\$title}</h1>{foreach \$rows as \$r}{if \$r.active}<li>{\$r.id} {\$r.name|upper} {\$r.price|number_format:2} {foreach \$r.tags as \$t}[{\$t|capitalize}]{/foreach} {\$r.owner.first|lower}</li>{else}<li class=off>{\$r.owner.last}</li>{/if}\n{foreachelse}none{/foreach}"
	. "{assign var=total value=0}{foreach \$rows as \$r}{\$total = \$total + \$r.price}{/foreach}<p>{\$rows|count} rows total {\$total|number_format:2}</p>";
$sm->assign('title', 'Rows & <more>');
$sm->assign('rows', $rows);
out('list', $sm->fetch('string:' . $list));
mark('render');

$o = [];
for ($i = 0; $i < 150; $i++) {
	$sm->assign('n', $i);
	$sm->assign('text', words(new Lcg($i + 1), 8));
	$o[] = $sm->fetch('string:{section name=s loop=$n start=0 step=7}{$smarty.section.s.index},{/section}{$text|truncate:20:"..."|replace:"a":"A"} {if $n is even}even{else}odd{/if} {$n|string_format:"%05d"}');
}
out('many', implode("\n", $o));
