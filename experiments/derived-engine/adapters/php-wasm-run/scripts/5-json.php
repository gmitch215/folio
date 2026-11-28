<?php
$x = 17; $items = [];
for ($i = 0; $i < %N% / 4; $i++) { $x = ($x * 1664525 + 1013904223) & 0xFFFFFFFF; $items[] = ['id' => $i, 'name' => 'n' . (($x >> 8) % 1000), 'tags' => [($x >> 8) % 10, ($x >> 12) % 10], 'ok' => $i % 3 === 0]; }
$j = json_encode($items);
$b = json_decode($j, true);
$t = 0; foreach ($b as $it) $t += $it['tags'][0] + ($it['ok'] ? 1 : 0);
echo "json ", strlen($j), " ", count($b), " ", $t, " ", md5($j), "\n";
