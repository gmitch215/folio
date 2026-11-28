<?php
require "$argv[3]/common.php";
$data = $argv[1];
[$N, $M] = ['s' => [150, 1500], 'm' => [400, 4000]][$argv[2]];
require "$data/vendor/autoload.php";

use Cron\CronExpression;

mark('init');
$r = new Lcg(81);
$fields = [fn () => ['*', '*/5', '0', '15,45', '10-20/3', (string) ($r->next() % 60)][$r->next() % 6],
	fn () => ['*', '*/2', '0', '8-18', '3,9,21', (string) ($r->next() % 24)][$r->next() % 6],
	fn () => ['*', '1', '1-15', '*/7', '15,L', 'L'][$r->next() % 6],
	fn () => ['*', '*/3', '1,6,12', '2-8'][$r->next() % 4],
	fn () => ['*', '1-5', '0,6', 'MON-FRI', '3#2', '5L'][$r->next() % 6]];
$exprs = [];
for ($i = 0; $i < $N; $i++) $exprs[] = implode(' ', array_map(fn ($f) => $f(), $fields));
$exprs = array_merge($exprs, ['@daily', '@hourly', '@weekly', '@monthly']);
mark('gen');

$start = new DateTimeImmutable('2026-01-01 00:00:00', new DateTimeZone('UTC'));
$o = [];
foreach ($exprs as $e) {
	if (!CronExpression::isValidExpression($e)) { $o[] = "$e invalid"; continue; }
	$c = new CronExpression($e);
	$runs = $c->getMultipleRunDates(5, $start, false, false, 'UTC');
	$o[] = $e . ' | ' . implode(',', array_map(fn ($d) => $d->format('md-Hi'), $runs)) . ' | ' . $c->getPreviousRunDate($start)->format('Y-m-d H:i');
}
out('runs', implode("\n", $o));
mark('runs');

$c = new CronExpression('*/7 */3 * * *');
$d = $start;
$n = 0;
for ($i = 0; $i < $M; $i++) { $d = $c->getNextRunDate($d); $n++; }
echo "walk $n ", $d->format('Y-m-d H:i'), "\n";
$due = 0;
for ($i = 0; $i < $M; $i++) if ($c->isDue($start->modify("+$i minutes"))) $due++;
echo "due $due\n";
