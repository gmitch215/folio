local List = require 'pl.List'
local tablex = require 'pl.tablex'
local stringx = require 'pl.stringx'
local pretty = require 'pl.pretty'
local template = require 'pl.template'
local Set = require 'pl.Set'
local OrderedMap = require 'pl.OrderedMap'

PHASES = { 'gen', 'list', 'strings', 'pretty', 'template' }
local rows

function phase_gen()
	rows = tree(lcg(3), P.n)
	emit('rows', #rows)
end

function phase_list()
	local l = List(rows)
	local act = l:filter(function(r) return r.active end)
	local names = act:map(function(r) return r.name end)
	names:sort()
	local ids = List.range(1, #rows):map(function(i) return rows[i].price % 97 end)
	local s = Set(ids)
	local sorted = ids:clone()
	sorted:sort()
	local om = OrderedMap()
	for i = 1, #rows, 7 do om:set(rows[i].name .. i, rows[i].id) end
	emit('list', #act, H(names:join(',')), Set.len(s), H(sorted:join(',')), #om:keys(), H(table.concat(om:keys(), '|')))
	local zipped = tablex.zip({ 1, 2, 3 }, { 'a', 'b', 'c' })
	emit('tablex', H(canon(zipped)), tablex.deepcompare(rows[1], rows[1]), tablex.size(rows[2]), #tablex.keys(rows[1].owner))
end

function phase_strings()
	local acc = {}
	for i = 1, #rows do
		local r = rows[i]
		local line = '  ' .. r.name .. ',' .. r.owner.first .. ' ' .. r.owner.last .. ',' .. r.price .. '  '
		local parts = stringx.split(stringx.strip(line), ',')
		acc[#acc + 1] = stringx.title(parts[1]) .. '|' .. parts[2]:upper() .. '|' .. stringx.ljust(parts[3], 8, '.') .. '|' .. stringx.center(parts[3], 9, '*')
		acc[#acc + 1] = tostring(stringx.startswith(parts[1], 'a')) .. tostring(stringx.endswith(parts[1], 'e')) .. stringx.count(parts[1], 'a') .. stringx.replace(parts[1], 'a', 'A')
	end
	emit('strings', #acc, H(table.concat(acc, '\n')))
end

function phase_pretty()
	local sample = {}
	for i = 1, math.min(#rows, P.p) do
		local r = rows[i]
		sample[i] = { id = r.id, tags = r.tags, owner = r.owner, active = r.active, name = r.name }
	end
	local text = pretty.write(sample, ' ')
	local back = pretty.read(text)
	emit('pretty', #text, H(text), H(canon(back)), canon(back) == canon(sample))
end

function phase_template()
	local tpl = [[
# for i, r in ipairs(rows) do
$(i): $(r.name) ($(r.owner.first)) $(r.price)
# end
total: $(#rows)
]]
	local sub = {}
	for i = 1, math.min(#rows, P.p) do sub[i] = rows[i] end
	local out = assert(template.substitute(tpl, { rows = sub, ipairs = ipairs, _parent = _G }))
	emit('template', #out, H(out))
end
