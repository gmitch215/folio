<?php
require "$argv[3]/common.php";
$data = $argv[1];
$N = ['s' => 4000, 'm' => 15000][$argv[2]];
require "$data/vendor/autoload.php";

use Symfony\Component\Yaml\Yaml;

mark('init');
$rows = tree(new Lcg(9), $N);
mark('gen');

$yaml = Yaml::dump(['items' => $rows, 'meta' => ['count' => $N, 'name' => 'catalog: "main"']], 6, 2);
out('dump', $yaml);
mark('dump');

$back = Yaml::parse($yaml);
out('parse', $back);
echo 'roundtrip ', $back['items'] == $rows ? 'equal' : 'differ', "\n";
mark('parse');

$flow = Yaml::dump($rows[0], 0, 2, Yaml::DUMP_OBJECT_AS_MAP);
echo $flow, "\n";
out('flow', array_map(fn ($r) => Yaml::dump($r, 0), array_slice($rows, 0, 300)));
$doc = "defaults: &d\n  retries: 3\n  tags: [a, b, c]\nprod:\n  <<: *d\n  host: \"example.org\"\n  multi: |\n    line one\n    line two\n";
echo json_encode(Yaml::parse($doc)), "\n";
