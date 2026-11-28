<?php
// sets the staged users' passwords in the instance's copy; the host generates them per run
use Drupal\Core\DrupalKernel;
use Symfony\Component\HttpFoundation\Request;

$pw = json_decode(file_get_contents(isset($argv[1]) ? $argv[1] : '/pw.json'), true);
chdir($pw['root']);
$autoloader = require $pw['root'] . '/autoload.php';
$request = Request::create('http://localhost/');
$kernel = DrupalKernel::createFromRequest($request, $autoloader, 'prod');
$kernel->boot();
$kernel->preHandle($request);
foreach ($pw['users'] as $name => $pass) {
	$user = user_load_by_name($name);
	$user->setPassword($pass);
	$user->save();
}
