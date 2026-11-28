<?php
require "$argv[3]/common.php";
$data = $argv[1];
$N = ['s' => 100, 'm' => 300][$argv[2]];
require "$data/vendor/autoload.php";

use BaconQrCode\Common\ErrorCorrectionLevel;
use BaconQrCode\Encoder\Encoder;
use BaconQrCode\Renderer\Image\SvgImageBackEnd;
use BaconQrCode\Renderer\ImageRenderer;
use BaconQrCode\Renderer\RendererStyle\RendererStyle;
use BaconQrCode\Writer;

if (!function_exists('iconv')) {
	function iconv($from, $to, $s) { return mb_convert_encoding($s, $to, $from); }
}
mark('init');
$r = new Lcg(41);
$texts = [];
for ($i = 0; $i < $N; $i++) $texts[] = 'https://example.org/' . words($r, 1 + $i % 6) . '?id=' . $i . '&k=' . h($i);
mark('gen');

$levels = [ErrorCorrectionLevel::L(), ErrorCorrectionLevel::M(), ErrorCorrectionLevel::Q(), ErrorCorrectionLevel::H()];
$acc = [];
foreach ($texts as $i => $t) {
	$q = Encoder::encode($t, $levels[$i % 4], Encoder::DEFAULT_BYTE_MODE_ENCODING);
	$m = $q->getMatrix();
	$acc[] = $q->getVersion()->getVersionNumber() . ':' . $m->getWidth() . ':' . $q->getMaskPattern() . ':' . h($m->__toString());
}
out('matrix', $acc);
mark('encode');

$writer = new Writer(new ImageRenderer(new RendererStyle(200, 2), new SvgImageBackEnd()));
$svg = [];
foreach (array_slice($texts, 0, intdiv($N, 2)) as $t) $svg[] = $writer->writeString($t);
out('svg', implode("\n", $svg));
