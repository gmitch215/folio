<?php
require "$argv[3]/common.php";
$data = $argv[1];
$N = ['s' => 300, 'm' => 700][$argv[2]];
require "$data/vendor/autoload.php";

use Highlight\Highlighter;

$hl = new Highlighter();
mark('init');

function phpsrc(Lcg $r, $n) {
	$o = ["<?php\nnamespace App;\n"];
	for ($i = 0; $i < $n; $i++) {
		$o[] = "/** doc " . words($r, 3) . " */\nclass C$i extends Base implements I$i {\n\tconst K = " . ($r->next() % 1000) . ";\n\tprivate \$v = ['a' => " . $r->next() % 10 . ", \"b\" => 'str $i'];\n"
			. "\tpublic function m$i(int \$x, ?string \$y = null): array {\n\t\t// " . words($r, 3) . "\n\t\tforeach (\$this->v as \$k => \$e) { if (\$e > \$x && preg_match('/a+b/', \$y)) { return [\$k, \$e * 2.5]; } }\n\t\treturn [];\n\t}\n}\n";
	}
	return implode("\n", $o);
}
function jssrc(Lcg $r, $n) {
	$o = [];
	for ($i = 0; $i < $n; $i++) $o[] = "// " . words($r, 3) . "\nexport async function f$i(a, b = {}) {\n  const re = /ab+c/gi; let s = `t\${a}` + 'x';\n  for (let i = 0; i < " . ($r->next() % 50) . "; i++) { if (a?.[i] === null) continue; s += b.k ?? i * 2; }\n  return new Map([[1, s]]);\n}\n";
	return implode("\n", $o);
}
function pysrc(Lcg $r, $n) {
	$o = [];
	for ($i = 0; $i < $n; $i++) $o[] = "# " . words($r, 3) . "\n@decorator\nclass K$i(Base):\n    def m(self, x, y=None):\n        '''doc $i'''\n        return [v * 2 for v in range(" . ($r->next() % 30) . ") if v % 3 == 0 and x is not None]\n";
	return implode("\n", $o);
}
function jsonsrc(Lcg $r, $n) { return json_encode(tree($r, $n), JSON_PRETTY_PRINT); }
function sqlsrc(Lcg $r, $n) {
	$o = [];
	for ($i = 0; $i < $n; $i++) $o[] = "SELECT a.id, COUNT(*) AS n, 'x$i' FROM t$i a LEFT JOIN u ON u.id = a.id WHERE a.k > " . ($r->next() % 99) . " -- " . words($r, 2) . "\nGROUP BY a.id ORDER BY n DESC;";
	return implode("\n", $o);
}
$srcs = ['php' => phpsrc(new Lcg(1), $N), 'javascript' => jssrc(new Lcg(2), $N), 'python' => pysrc(new Lcg(3), $N),
	'json' => jsonsrc(new Lcg(4), $N), 'sql' => sqlsrc(new Lcg(5), $N)];
mark('gen');

foreach ($srcs as $lang => $code) {
	$r = $hl->highlight($lang, $code);
	echo "$lang ", strlen($code), ' ', $r->relevance, ' ', strlen($r->value), ' ', h($r->value), "\n";
	mark("hl-$lang");
}
$r = $hl->highlightAuto($srcs['python']);
echo 'auto ', $r->language, "\n";
