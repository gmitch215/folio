<?php
// staging: adds article nodes to a staged copy's database, deterministic titles, bodies and dates.
// usage: php -d auto_prepend_file=prepend.php seed.php <root> <first-index> <last-index>
use Drupal\Core\DrupalKernel;
use Drupal\node\Entity\Node;
use Symfony\Component\HttpFoundation\Request;

[, $root, $from, $to] = $argv;
chdir($root);
$autoloader = require $root . '/autoload.php';
$request = Request::create('http://localhost/');
$kernel = DrupalKernel::createFromRequest($request, $autoloader, 'prod');
$kernel->boot();
$kernel->preHandle($request);

$words = ['archive', 'budget', 'campus', 'delivery', 'engine', 'forum', 'garden', 'harbor', 'index', 'journal',
	'kernel', 'ledger', 'module', 'network', 'orbit', 'portal', 'queue', 'report', 'schema', 'theme'];
$channel = \Drupal::entityTypeManager()->getStorage('taxonomy_term')->loadByProperties(['name' => 'Folio']);
$tid = $channel ? (int) key($channel) : null;
for ($i = (int) $from; $i <= (int) $to; $i++) {
	$p = [];
	for ($k = 0; $k < 6; $k++) {
		$s = [];
		for ($w = 0; $w < 40; $w++) {
			$s[] = $words[($i * 7 + $k * 13 + $w * 3) % 20];
		}
		$p[] = '<p>' . ucfirst(implode(' ', $s)) . '.</p>';
	}
	$node = Node::create([
		'type' => 'article',
		'title' => sprintf('Staged article %05d %s', $i, $words[$i % 20]),
		'uid' => 3,
		'status' => 1,
		'promote' => 1,
		'created' => 1790000000 + $i * 600,
		'changed' => 1790000000 + $i * 600,
		'body' => ['value' => implode("\n", $p), 'format' => 'basic_html'],
	]);
	if ($tid !== null && $node->hasField('field_channel')) {
		$node->set('field_channel', $tid);
	}
	$node->save();
	if ($i % 250 === 0) {
		fwrite(STDERR, "seeded $i\n");
	}
}
echo json_encode(['last' => (int) $to]) . "\n";
