<?php
require "$argv[3]/common.php";
$data = $argv[1];
$N = ['s' => 3000, 'm' => 10000][$argv[2]];
require "$data/vendor/autoload.php";

use Nette\Neon\Neon;

mark('init');
$rows = tree(new Lcg(17), $N);
mark('gen');

$neon = Neon::encode(['services' => $rows, 'name' => 'app: "x"', 'flag' => true, 'nothing' => null], true);
out('encode', $neon);
mark('encode');

$back = Neon::decode($neon);
out('decode', $back);
echo 'equal ', $back['services'] == $rows ? 'yes' : 'no', "\n";
mark('decode');

$conf = "parameters:\n\tdb: {host: localhost, port: 5432}\n\tlist: [1, 2.5, 'three', true, null]\nservices:\n\t- Foo(a, b: 2)\n\t- Bar::create(1)\n";
echo json_encode(Neon::decode($conf), JSON_PARTIAL_OUTPUT_ON_ERROR), "\n";
out('inline', array_map(fn ($r) => Neon::encode($r), array_slice($rows, 0, 400)));
