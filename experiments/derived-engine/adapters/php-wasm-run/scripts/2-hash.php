<?php
$h = 'seed';
for ($i = 0; $i < %K%; $i++) $h = md5($h . $i);
echo "md5 ", $h, " ", crc32($h), " ", sha1($h), "\n";
