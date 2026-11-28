var _ = LIB;
var PHASES = ['gen', 'collections', 'objects', 'strings'];
var ROWS;

function phase_gen() {
	ROWS = tree(lcg(3), P.n);
	emit('rows', ROWS.length);
}

function phase_collections() {
	var g = _.groupBy(ROWS, function (r) {
		return r.owner.age % 10;
	});
	emit('groupBy', _.size(g), H(canon(_.mapValues(g, 'length'))));
	var sorted = _.orderBy(ROWS, ['owner.age', 'price'], ['desc', 'asc']);
	emit('orderBy', sorted[0].id, sorted[sorted.length - 1].id, H(_.map(sorted, 'id').join(',')));
	var part = _.partition(ROWS, 'active');
	emit('partition', part[0].length, part[1].length);
	emit(
		'uniq',
		_.uniq(_.flatMap(ROWS, 'tags')).length,
		_.countBy(ROWS, 'active').true,
		_.sumBy(ROWS, 'price'),
		_.maxBy(ROWS, 'price').id
	);
	emit(
		'chunk',
		_.chunk(ROWS, 7).length,
		_.zip([1, 2], ['a', 'b']).length,
		_.keyBy(ROWS, 'id')[5].name
	);
	emit('chain', _(ROWS).filter('active').map('price').take(20).sum());
}

function phase_objects() {
	var acc = [];
	for (var i = 0; i < Math.min(ROWS.length, P.p); i++) {
		var r = ROWS[i];
		var c = _.cloneDeep(r);
		c.owner.age++;
		acc.push(
			[
				_.isEqual(r, c),
				_.get(c, 'owner.first'),
				_.pick(c, ['id', 'name']).id,
				_.omit(c, ['tags', 'owner']).price,
				_.merge({}, r, { owner: { age: 1 } }).owner.last.length
			].join(':')
		);
	}
	emit('objects', acc.length, H(acc.join('\n')));
	emit(
		'paths',
		canon(_.set({}, 'a.b[2].c', 1)),
		_.has({ a: { b: 1 } }, 'a.b'),
		_.toPairs({ x: 1, y: 2 }).length,
		canon(_.invert({ a: 'x', b: 'y' }))
	);
}

function phase_strings() {
	var acc = [];
	for (var i = 0; i < Math.min(ROWS.length, P.p); i++) {
		var n = ROWS[i].name;
		acc.push(
			[
				_.camelCase(n),
				_.kebabCase(n),
				_.snakeCase(n),
				_.startCase(n),
				_.capitalize(n),
				_.truncate(n, { length: 8 }),
				_.padStart(String(ROWS[i].price), 7, '0'),
				_.escape('<' + n + '>')
			].join('|')
		);
	}
	emit('strings', acc.length, H(acc.join('\n')));
	var t = _.template(
		'<% _.forEach(rows, function(r) { %><li><%- r.name %> <%= r.price %></li><% }); %>'
	);
	var out = t({ rows: ROWS.slice(0, P.p) });
	emit('template', out.length, H(out));
}
