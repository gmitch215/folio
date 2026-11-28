<?php
require "$argv[3]/common.php";
$data = $argv[1];
[$N, $M] = ['s' => [1500, 40000], 'm' => [3000, 80000]][$argv[2]];
require "$data/vendor/autoload.php";

mark('init');
$r = new Lcg(91);
$routes = [];
for ($i = 0; $i < $N; $i++) {
	$a = WORDS[$r->next() % count(WORDS)];
	switch ($i % 4) {
		case 0: $routes[] = ['GET', "/$a/$i"]; break;
		case 1: $routes[] = ['GET', "/$a/{id:\\d+}/part$i"]; break;
		case 2: $routes[] = ['POST', "/$a/{name}/sub$i/{rest:.+}"]; break;
		default: $routes[] = ['GET', "/$a/{x}/{y:[a-z]+}/r" . $i . "[/{opt}]"];
	}
}
mark('gen');

$d = FastRoute\simpleDispatcher(function (FastRoute\RouteCollector $rc) use ($routes) {
	foreach ($routes as $i => [$m, $p]) $rc->addRoute($m, $p, "h$i");
});
mark('build');

$counts = [0, 0, 0];
$acc = [];
for ($k = 0; $k < $M; $k++) {
	$i = $r->next() % $N;
	$a = WORDS[$r->next() % count(WORDS)];
	$uri = ['/' . $a . '/' . $i, "/$a/" . ($r->next() % 5000) . "/part$i", "/$a/nm$k/sub$i/x/y", "/$a/q/abc/r$i/o$k", "/nowhere/$k"][$k % 5];
	$res = $d->dispatch($k % 7 == 0 ? 'POST' : 'GET', $uri);
	$counts[$res[0]]++;
	if ($k % 500 == 0) $acc[] = $res[0] . (isset($res[1]) && is_string($res[1]) ? $res[1] : '') . json_encode($res[2] ?? []);
}
echo json_encode($counts), "\n";
out('samples', $acc);
