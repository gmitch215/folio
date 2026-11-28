<?php
// shared by the l11 php adapters: boundary marker, Park-Miller generator (31-bit, same on 32 and 64 bit php), text generators
error_reporting(E_ALL & ~E_DEPRECATED);
date_default_timezone_set('UTC');

function mark($n) { echo "@@FOLIO:$n\n"; flush(); }

class Lcg {
	private $s;
	function __construct($s) { $this->s = $s; }
	function next() {
		$hi = intdiv($this->s, 127773);
		$s = 16807 * ($this->s % 127773) - 2836 * $hi;
		$this->s = $s > 0 ? $s : $s + 2147483647;
		return $this->s;
	}
	function pick($a) { return $a[$this->next() % count($a)]; }
}

function h($s) { return substr(hash('sha256', (string) $s), 0, 16); }

function out($name, $v) { echo $name, ' ', is_string($v) ? strlen($v) . ' ' . h($v) : h(json_encode($v)), "\n"; }

const WORDS = ['alpha', 'beta', 'gamma', 'delta', 'omega', 'sigma', 'kappa', 'theta', 'lambda', 'zeta', 'river',
	'stone', 'cloud', 'forest', 'ember', 'harbor', 'signal', 'window', 'garden', 'bridge', 'copper', 'meadow'];

function words(Lcg $r, $n) {
	$o = [];
	for ($i = 0; $i < $n; $i++) $o[] = WORDS[$r->next() % count(WORDS)];
	return implode(' ', $o);
}

function sentence(Lcg $r) {
	$s = ucfirst(words($r, 4 + $r->next() % 9));
	return $s . ['.', '.', '!', '?'][$r->next() % 4];
}

function paragraph(Lcg $r, $n = 4) {
	$o = [];
	for ($i = 0; $i < $n; $i++) $o[] = sentence($r);
	return implode(' ', $o);
}

// a markdown document with headings, emphasis, links, lists, code and a table, n sections
function mdoc(Lcg $r, $n) {
	$o = [];
	for ($i = 0; $i < $n; $i++) {
		$o[] = '## Section ' . $i . ' ' . words($r, 2);
		$o[] = paragraph($r, 3) . ' *' . words($r, 2) . '* and **' . words($r, 2) . '** with a [link](http://example.com/' . words($r, 1) . '?id=' . $i . ') and `code' . $i . '`.';
		$o[] = "- " . sentence($r) . "\n- " . sentence($r) . "\n  - " . words($r, 3) . "\n- " . sentence($r);
		$o[] = "1. " . words($r, 3) . "\n2. " . words($r, 3) . "\n3. " . words($r, 3);
		$o[] = "> " . sentence($r);
		$o[] = "```\nfunction f" . $i . "() { return " . ($r->next() % 100) . "; }\n```";
		if ($i % 3 == 0) $o[] = "| a | b | c |\n|---|---|---|\n| " . words($r, 1) . " | " . ($r->next() % 100) . " | " . words($r, 1) . " |";
	}
	return implode("\n\n", $o) . "\n";
}

// a nested data tree used by the template, yaml and query workloads
function tree(Lcg $r, $n) {
	$rows = [];
	for ($i = 0; $i < $n; $i++) {
		$rows[] = [
			'id' => $i,
			'name' => words($r, 2),
			'price' => ($r->next() % 100000) / 100,
			'tags' => array_map(fn () => $r->pick(WORDS), range(1, 1 + $r->next() % 4)),
			'owner' => ['first' => ucfirst($r->pick(WORDS)), 'last' => ucfirst($r->pick(WORDS)), 'age' => 18 + $r->next() % 60],
			'active' => ($r->next() & 1) == 1,
		];
	}
	return $rows;
}
