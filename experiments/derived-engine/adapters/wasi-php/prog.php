<?php
$data = $argv[1];
$size = $argv[2];
$P = [
	's' => ['rec' => 15000, 'corp' => 2000000, 'rows' => 30000, 'nodes' => 15000, 'edges' => 75000, 'mat' => 120],
	'm' => ['rec' => 25000, 'corp' => 4000000, 'rows' => 60000, 'nodes' => 30000, 'edges' => 150000, 'mat' => 160],
][$size];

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
}

function h($s) { return substr(hash('sha256', $s), 0, 16); }

function doc($n) {
	$r = new Lcg(7);
	$words = ['alpha', 'beta', 'gamma', 'delta', 'omega', 'sigma', 'kappa', 'theta'];
	$recs = [];
	for ($i = 0; $i < $n; $i++) {
		$tags = [];
		$nt = $r->next() % 5;
		for ($j = 0; $j < $nt; $j++) $tags[] = $words[$r->next() % 8];
		$b = [];
		for ($j = 0; $j < 4; $j++) $b[] = $r->next() % 9;
		$recs[] = [
			'id' => $i,
			'name' => $words[$r->next() % 8] . '-' . ($r->next() % 1000),
			'score' => ($r->next() % 100000) / 100,
			'tags' => $tags,
			'nested' => ['a' => $r->next() % 50, 'b' => $b, 'ok' => ($r->next() & 1) == 1],
			'note' => ($r->next() % 7 == 0) ? null : str_repeat('n', $r->next() % 20),
		];
	}
	return ['records' => $recs, 'count' => $n];
}

function t_json($P) {
	$d = doc($P['rec']);
	$s = json_encode($d);
	$d2 = json_decode($s, true);
	if ($d2 != $d) throw new Exception('json mismatch');
	$s2 = json_encode($d2, JSON_PRETTY_PRINT);
	echo "json ", strlen($s), " ", h($s), " ", strlen($s2), " ", h($s2), "\n";
}

function t_regex($P, $data) {
	$text = file_get_contents("$data/corpus.txt", false, null, 0, $P['corp']);
	$nw = preg_match_all('/[A-Za-z_][A-Za-z0-9_]{2,}/', $text, $m);
	$cnt = array_count_values($m[0]);
	$keys = array_keys($cnt);
	usort($keys, function ($a, $b) use ($cnt) { return $cnt[$b] <=> $cnt[$a] ?: strcmp($a, $b); });
	$top = array_slice($keys, 0, 3);
	$topv = [];
	foreach ($top as $k) $topv[] = "$k=" . $cnt[$k];
	$nd = preg_match_all('/^\s*(?:def|class)\s+([A-Za-z_]\w*)/m', $text, $dm);
	$defs = array_unique($dm[1]);
	sort($defs, SORT_STRING);
	$nn = preg_match_all('/\b\d+\.\d+\b/', $text);
	$ns = preg_match_all("/'([^'\\\\\n]{0,40})'/", $text);
	$sub = preg_replace('/\s+/', ' ', $text);
	echo "regex $nw ", count($cnt), " ", implode(',', $topv), " $nd ", h(implode('|', $defs)), " $nn $ns ", strlen($sub), " ", h($sub), "\n";
}

function t_sqlite($P) {
	$db = new PDO('sqlite::memory:');
	$db->setAttribute(PDO::ATTR_ERRMODE, PDO::ERRMODE_EXCEPTION);
	$db->exec('pragma temp_store = memory');
	$db->exec('create table t(id integer primary key, k integer, grp text, v integer)');
	$db->exec('create table g(grp text primary key, w integer)');
	$r = new Lcg(11);
	$db->beginTransaction();
	$st = $db->prepare('insert into g values(?,?)');
	for ($i = 0; $i < 40; $i++) $st->execute([sprintf('g%02d', $i), $i * 3 + 1]);
	$st = $db->prepare('insert into t values(?,?,?,?)');
	for ($i = 0; $i < $P['rows']; $i++) $st->execute([$i, $r->next() % 5000, sprintf('g%02d', $r->next() % 40), $r->next() % 100000]);
	$db->commit();
	$db->exec('create index tk on t(k)');
	$a = $db->query('select grp, count(*), cast(sum(v) as text), max(k) from t group by grp order by grp')->fetchAll(PDO::FETCH_NUM);
	$b = $db->query('select g.grp, cast(sum(t.v * g.w) as text) from t join g on g.grp = t.grp where t.k < 2500 group by g.grp order by 2 desc, 1 limit 5')->fetchAll(PDO::FETCH_NUM);
	$c = $db->query('select k, count(*) from t group by k order by 2 desc, 1 limit 5')->fetchAll(PDO::FETCH_NUM);
	$db->exec('delete from t where k % 3 = 0');
	$e = $db->query('select count(*), cast(sum(k) as text) from t')->fetch(PDO::FETCH_NUM);
	echo "sqlite ", h(json_encode($a)), " ", h(json_encode($b)), " ", json_encode($c), " ", json_encode($e), "\n";
}

function t_graph($P) {
	$n = $P['nodes']; $m = $P['edges'];
	$r = new Lcg(5);
	$adj = array_fill(0, $n, []);
	for ($i = 0; $i < $m; $i++) {
		$a = $r->next() % $n; $b = $r->next() % $n; $w = 1 + $r->next() % 100;
		$adj[$a][] = [$b, $w];
		$adj[$b][] = [$a, $w];
	}
	$dist = [0 => 0];
	$pq = new SplPriorityQueue();
	$pq->setExtractFlags(SplPriorityQueue::EXTR_BOTH);
	$pq->insert(0, 0);
	$done = [];
	while (!$pq->isEmpty()) {
		$x = $pq->extract();
		$u = $x['data'];
		$d = -$x['priority'];
		if (isset($done[$u])) continue;
		$done[$u] = true;
		foreach ($adj[$u] as [$v, $w]) {
			$nd = $d + $w;
			if (!isset($dist[$v]) || $nd < $dist[$v]) {
				$dist[$v] = $nd;
				$pq->insert($v, -$nd);
			}
		}
	}
	echo "graph ", count($dist), " ", array_sum($dist), " ", max($dist), "\n";
}

function t_matrix($P) {
	$n = $P['mat'];
	$a = []; $b = [];
	for ($i = 0; $i < $n; $i++) for ($j = 0; $j < $n; $j++) {
		$a[$i][$j] = (($i * 7 + $j * 3) % 11) - 5;
		$b[$i][$j] = (($i * 5 + $j * 2) % 13) - 6;
	}
	$c = [];
	for ($i = 0; $i < $n; $i++) {
		$row = array_fill(0, $n, 0);
		for ($k = 0; $k < $n; $k++) {
			$aik = $a[$i][$k];
			$bk = $b[$k];
			for ($j = 0; $j < $n; $j++) $row[$j] += $aik * $bk[$j];
		}
		$c[] = $row;
	}
	$tr = 0; $sum = 0;
	for ($i = 0; $i < $n; $i++) { $tr += $c[$i][$i]; $sum += array_sum($c[$i]); }
	$img = imagecreatetruecolor(256, 256);
	for ($y = 0; $y < 256; $y++) for ($x = 0; $x < 256; $x++) imagesetpixel($img, $x, $y, (($x * $y) & 255) << 8 | ($x ^ $y));
	$crc = 0;
	for ($y = 0; $y < 256; $y += 7) for ($x = 0; $x < 256; $x += 5) $crc = ($crc * 31 + imagecolorat($img, $x, $y)) & 0xFFFFF;
	echo "matrix $n $tr $sum $crc\n";
}

mark('init');
t_json($P);
mark('json');
t_regex($P, $data);
mark('regex');
t_sqlite($P);
mark('sqlite');
t_graph($P);
mark('graph');
t_matrix($P);
mark('done');
