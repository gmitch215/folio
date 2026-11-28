local lustache = require 'lustache'

PHASES = { 'gen', 'render', 'many' }
local rows

function phase_gen()
	rows = tree(lcg(3), P.n)
	for _, r in ipairs(rows) do
		local t = {}
		for i, tag in ipairs(r.tags) do t[i] = { tag = tag } end
		r.taglist = t
	end
	emit('rows', #rows)
end

function phase_render()
	local tpl = '<h1>{{title}}</h1><ul>{{#rows}}<li class="{{#active}}on{{/active}}{{^active}}off{{/active}}">{{id}} {{name}} {{#taglist}}[{{tag}}]{{/taglist}} {{owner.first}} {{{owner.last}}}</li>\n{{/rows}}</ul>{{^rows}}<p>empty</p>{{/rows}}{{! comment }}<p>{{count}} &amp; {{&raw}}</p>'
	local out = lustache:render(tpl, { title = 'A <b> title', rows = rows, count = #rows, raw = '<i>x</i>' })
	emit('list', #out, H(out))
end

function phase_many()
	local o = {}
	for i = 1, P.k do
		local items = {}
		for j = 0, 4 do items[#items + 1] = rows[(i + j - 1) % #rows + 1] end
		o[#o + 1] = lustache:render('{{#items}}{{name}}:{{price}};{{/items}}{{#lambda}}text {{x}}{{/lambda}}', {
			items = items, x = i, lambda = function(text, render) return string.upper(render(text)) end })
	end
	emit('many', #o, H(table.concat(o, '\n')))
end
