<?php
require "$argv[3]/common.php";
$data = $argv[1];
$N = ['s' => 2000, 'm' => 8000][$argv[2]];
require "$data/vendor/autoload.php";

$loader = new \Twig\Loader\ArrayLoader([
	'base.twig' => "<html><head><title>{% block title %}x{% endblock %}</title></head><body>{% block body %}{% endblock %}</body></html>",
	'macros.twig' => "{% macro row(p) %}<tr><td>{{ p.id }}</td><td>{{ p.name|title }}</td><td>{{ p.price|number_format(2, '.', ',') }}</td><td>{{ p.tags|join(', ')|upper }}</td></tr>{% endmacro %}",
	'list.twig' => "{% extends 'base.twig' %}{% import 'macros.twig' as m %}{% block title %}{{ title|e }}{% endblock %}"
		. "{% block body %}<table>{% for p in rows %}{% if p.active %}{{ m.row(p) }}{% else %}<tr class=\"off\"><td>{{ p.owner.first }} {{ p.owner.last|lower }}</td></tr>{% endif %}{% else %}<p>none</p>{% endfor %}</table>"
		. "<p>{{ rows|length }} rows, total {{ rows|map(p => p.price)|reduce((a, b) => a + b, 0)|round(2) }}</p>"
		. "{% set groups = rows|batch(7) %}{% for g in groups %}<div>{{ loop.index }}:{{ g|length }}:{{ (g|first).name|slice(0, 3) }}</div>{% endfor %}{% endblock %}",
	'inline.twig' => "{% for i in 1..n %}{{ i }}{% if i is divisible by(3) %}!{% endif %},{% endfor %}{{ text|split(' ')|sort|join('-') }}",
]);
$twig = new \Twig\Environment($loader, ['cache' => false, 'autoescape' => 'html', 'strict_variables' => true]);
mark('init');

$rows = tree(new Lcg(3), $N);
mark('gen');

out('list', $twig->render('list.twig', ['title' => 'Products <1>', 'rows' => $rows]));
mark('render');

$o = [];
for ($i = 0; $i < 200; $i++) $o[] = $twig->render('inline.twig', ['n' => 20 + $i % 30, 'text' => words(new Lcg($i + 1), 12)]);
out('inline', implode("\n", $o));
$twig2 = new \Twig\Environment(new \Twig\Loader\ArrayLoader(['t' => "{{ a }} {{ b|upper }} {% if c %}yes{% endif %}"]), ['cache' => false]);
out('many', array_map(fn ($i) => $twig2->render('t', ['a' => $i, 'b' => "v$i", 'c' => $i % 2]), range(1, 300)));
