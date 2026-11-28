<?php
require "$argv[3]/common.php";
$data = $argv[1];
$N = ['s' => 100, 'm' => 400][$argv[2]];
require "$data/vendor/autoload.php";

use PhpParser\Node;
use PhpParser\NodeTraverser;
use PhpParser\NodeVisitorAbstract;
use PhpParser\ParserFactory;
use PhpParser\PrettyPrinter\Standard;

$parser = (new ParserFactory())->createForNewestSupportedVersion();
$printer = new Standard();
mark('init');

// real source files: the library's own lib directory, sorted
$files = [];
$it = new RecursiveIteratorIterator(new RecursiveDirectoryIterator("$data/vendor/nikic/php-parser/lib/PhpParser", FilesystemIterator::SKIP_DOTS));
foreach ($it as $f) if (substr($f->getPathname(), -4) == '.php') $files[] = $f->getPathname();
sort($files);
$files = array_slice($files, 0, $N);
$srcs = [];
foreach ($files as $f) $srcs[substr($f, strlen($data))] = file_get_contents($f);
mark('read');

$asts = [];
foreach ($srcs as $name => $code) $asts[$name] = $parser->parse($code);
mark('parse');

class Counter extends NodeVisitorAbstract {
	public $c = [];
	public function enterNode(Node $n) { $k = $n->getType(); $this->c[$k] = ($this->c[$k] ?? 0) + 1; return null; }
}
$cnt = new Counter();
$tr = new NodeTraverser();
$tr->addVisitor($cnt);
foreach ($asts as $a) $tr->traverse($a);
ksort($cnt->c);
echo count($asts), ' files ', array_sum($cnt->c), ' nodes ', count($cnt->c), " types\n";
out('types', $cnt->c);
mark('walk');

$printed = [];
foreach ($asts as $name => $a) $printed[$name] = $printer->prettyPrintFile($a);
out('printed', $printed);
$re = 0;
foreach ($printed as $name => $p) { $a2 = $parser->parse($p); $re += count($a2); }
echo "reparsed $re\n";
