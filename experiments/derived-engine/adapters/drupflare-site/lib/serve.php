<?php
// one request through the Drupal kernel without index.php: no send(), no exit(). The response is
// left in /resp.body and /resp.meta for the host to read.
use Drupal\Component\Utility\Html;
use Drupal\Core\DrupalKernel;
use Symfony\Component\HttpFoundation\Request;

require_once '/shim/stub.php';
// headers set by earlier requests stay in this instance's list; the next response must not carry them
header_remove();
$req = json_decode(file_get_contents('/req.json'), true);
$_SERVER['REQUEST_METHOD'] = $req['method'];
$_SERVER['REQUEST_URI'] = $req['uri'];
$_SERVER['SCRIPT_NAME'] = '/index.php';
$_SERVER['SCRIPT_FILENAME'] = '/drupal/index.php';
$_SERVER['PHP_SELF'] = '/index.php';
$_SERVER['DOCUMENT_ROOT'] = '/drupal';
$_SERVER['HTTP_HOST'] = 'localhost';
$_SERVER['SERVER_NAME'] = 'localhost';
$_SERVER['SERVER_PORT'] = '80';
$_SERVER['SERVER_PROTOCOL'] = 'HTTP/1.1';
$_SERVER['SERVER_SOFTWARE'] = 'folio-stage';
$_SERVER['REMOTE_ADDR'] = '127.0.0.1';
$_SERVER['HTTPS'] = 'off';
$_SERVER['REQUEST_TIME'] = 1800000000;
$_SERVER['REQUEST_TIME_FLOAT'] = 1800000000.0;
$_SERVER['HTTP_ACCEPT'] = 'text/html,application/xhtml+xml';
if (!empty($req['cookie'])) { $_SERVER['HTTP_COOKIE'] = $req['cookie']; }
if ($req['method'] === 'POST') { $_SERVER['CONTENT_TYPE'] = 'application/x-www-form-urlencoded'; }
// the query string of the uri reaches php as $_GET and QUERY_STRING, as it does under php -S
$qs = (string) parse_url($req['uri'], PHP_URL_QUERY);
$_SERVER['QUERY_STRING'] = $qs;
parse_str($qs, $uriGet);
$_GET = array_merge($uriGet, $req['get'] ?? []);
// php parses bracketed form names (title[0][value]) into nested arrays; a flat copy would not
$_POST = [];
parse_str(http_build_query($req['post'] ?? []), $_POST);
$_COOKIE = $req['cookies'] ?? [];
$_REQUEST = array_merge($_GET, $_POST);
chdir('/drupal');

$autoloader = require '/drupal/autoload.php';
// the interpreter outlives a request, so Html's id registry and ajax flag would carry over from the
// last one (--2 suffixes); a native request starts with both clear
Html::resetSeenIds();
Html::setIsAjax(false);
if (function_exists('drupal_static_reset')) {
	drupal_static_reset();
}
$kernel = new DrupalKernel('prod', $autoloader);
$request = Request::createFromGlobals();
$response = $kernel->handle($request);
$response->sendHeaders();
// BigPipe fills its placeholders (the form tokens among them) in sendContent(), not in getContent()
ob_start();
$response->sendContent();
file_put_contents('/resp.body', ob_get_clean());
file_put_contents('/resp.meta', json_encode(['status' => $response->getStatusCode(), 'headers' => headers_list()]));
$kernel->terminate($request, $response);
