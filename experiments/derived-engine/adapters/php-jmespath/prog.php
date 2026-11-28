<?php
require "$argv[3]/common.php";
$data = $argv[1];
$N = ['s' => 7000, 'm' => 25000][$argv[2]];
require "$data/vendor/autoload.php";

mark('init');
$rows = tree(new Lcg(71), $N);
$doc = ['items' => $rows, 'meta' => ['n' => $N, 'tags' => array_slice(WORDS, 0, 8)]];
mark('gen');

$exprs = [
	'items[?active].name',
	'items[?price > `500`].{id: id, who: owner.first}',
	'length(items[?contains(tags, `"alpha"`)])',
	'sort_by(items, &price)[:5].id',
	'items[*].owner.age',
	'max_by(items, &owner.age).owner',
	'items[?owner.age >= `30` && active == `true`] | length(@)',
	'meta.tags | sort(@) | join(`,`, @)',
	'items[::97].[id, name, price]',
	'sum(items[*].price)',
	'items[?starts_with(name, `a`)].tags[]',
	'group_name: items[0].name',
];
$env = new JmesPath\Env();
$out = [];
foreach ($exprs as $e) {
	try { $out[$e] = JmesPath\Env::search($e, $doc); } catch (\Throwable $t) { $out[$e] = 'err'; }
	echo $e, ' ', h(json_encode($out[$e])), "\n";
}
mark('search');

$fn = JmesPath\Env::createRuntime();
$tot = 0;
for ($i = 0; $i < 60; $i++) $tot += count($fn('items[?owner.age > `' . (20 + $i % 40) . '`].id', $doc));
echo "queries $tot\n";
