local etlua = require 'etlua'

PHASES = { 'gen', 'compile', 'render' }
local rows, tpl

function phase_gen()
	rows = tree(lcg(3), P.n)
	emit('rows', #rows)
end

function phase_compile()
	tpl = assert(etlua.compile([[
<h1><%= title %></h1>
<% for i, r in ipairs(rows) do -%>
<li class="<%= r.active and 'on' or 'off' %>"><%= r.id %> <%- r.name %> <%= table.concat(r.tags, ',') %> <%= r.owner.first %></li>
<% end -%>
<p><%= #rows %> rows</p>
]]))
	local many = {}
	for i = 1, P.k do
		many[#many + 1] = assert(etlua.compile('<% for i = 1, n do %><%= i %><% if i % 3 == 0 then %>!<% end %>,<% end %> ' .. i .. ' <%= x %>'))
	end
	local o = {}
	for i, f in ipairs(many) do o[i] = f({ n = 10 + i % 20, x = 'v' }) end
	emit('compile', #many, H(table.concat(o, '\n')))
end

function phase_render()
	local out = tpl({ title = 'A <b> title', rows = rows, ipairs = ipairs, table = table })
	emit('render', #out, H(out))
	local esc = etlua.compile('<%= a %>|<%- a %>')
	emit('escape', esc({ a = '<a href="x">&\'' }))
end
