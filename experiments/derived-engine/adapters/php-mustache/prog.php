<?php
require "$argv[3]/common.php";
$data = $argv[1];
$N = ['s' => 4000, 'm' => 12000][$argv[2]];
require "$data/vendor/autoload.php";

$m = new Mustache_Engine(['partials' => [
	'row' => "<li class=\"{{#active}}on{{/active}}{{^active}}off{{/active}}\">{{id}} {{name}} {{#tags}}[{{.}}]{{/tags}} {{owner.first}} {{{owner.last}}}</li>",
]]);
mark('init');

$rows = tree(new Lcg(13), $N);
mark('gen');

$tpl = "<h1>{{title}}</h1><ul>{{#rows}}{{> row}}\n{{/rows}}</ul>{{^rows}}<p>empty</p>{{/rows}}{{! comment }}<p>{{count}} &amp; {{&raw}}</p>";
out('list', $m->render($tpl, ['title' => 'A <b> title', 'rows' => $rows, 'count' => $N, 'raw' => '<i>x</i>']));
mark('render');

$o = [];
for ($i = 0; $i < 400; $i++) {
	$o[] = $m->render("{{#items}}{{name}}:{{price}};{{/items}}{{#lambda}}text {{x}}{{/lambda}}", [
		'items' => array_slice($rows, $i, 5),
		'x' => $i,
		'lambda' => function ($text, $mm) { return strtoupper($mm->render($text)); },
	]);
}
out('many', implode("\n", $o));
