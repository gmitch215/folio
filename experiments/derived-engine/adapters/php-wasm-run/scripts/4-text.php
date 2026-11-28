<?php
$x = 5; $w = [];
for ($i = 0; $i < %N%; $i++) { $x = ($x * 1664525 + 1013904223) & 0xFFFFFFFF; $w[] = 'w' . base_convert((string)($x >> 20), 10, 36) . str_repeat('ab', ($x >> 8) % 3); }
$t = implode(' ', $w);
echo "text ", strlen($t), " ", preg_match_all('/ab+/', $t), " ", count(explode(' ', $t)), " ", crc32($t), " ", substr_count($t, 'wab'), "\n";
