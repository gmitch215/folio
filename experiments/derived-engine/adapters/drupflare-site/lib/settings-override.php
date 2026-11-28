
// the wasm run reaches sqlite through the cfw_do_sqlite driver (node bridge)
$databases['default']['default'] = [
	'driver' => 'cfw_do_sqlite',
	'namespace' => 'Drupal\\cfw_do_sqlite\\Driver\\Database\\cfw_do_sqlite',
	'autoload' => 'modules/custom/cfw_do_sqlite/src/Driver/Database/cfw_do_sqlite/',
	'prefix' => '',
	'lane' => 0,
	'lanes' => 0,
];
$class_loader->addPsr4(
	'Drupal\\sqlite\\Driver\\Database\\sqlite\\',
	$app_root . '/core/modules/sqlite/src/Driver/Database/sqlite/',
);
require_once $app_root . '/modules/custom/cfw_do_sqlite/src/pdo-shim.php';
$class_loader->addPsr4('Drupal\\drupflare\\', $app_root . '/modules/custom/drupflare/src/');
