<?php
$n = %N%;
$s = array_fill(0, $n + 1, true);
$s[0] = $s[1] = false;
for ($i = 2; $i * $i <= $n; $i++) if ($s[$i]) for ($j = $i * $i; $j <= $n; $j += $i) $s[$j] = false;
echo "primes ", count(array_filter($s)), "\n";
