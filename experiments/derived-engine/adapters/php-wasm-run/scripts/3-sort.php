<?php
$x = 99; $a = [];
for ($i = 0; $i < %N%; $i++) { $x = ($x * 1664525 + 1013904223) & 0xFFFFFFFF; $a[] = $x >> 8; }
sort($a);
$s = 0;
for ($i = 0; $i < count($a); $i += 1000) $s = ($s + $a[$i]) % 1000000007;
echo "sort ", implode(',', array_slice($a, 0, 5)), " ", $s, " ", end($a), "\n";
