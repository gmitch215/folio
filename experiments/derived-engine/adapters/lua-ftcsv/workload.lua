local ftcsv = require 'ftcsv'

PHASES = { 'gen', 'parse', 'encode', 'options' }
local csv, rows

local function q(s) return '"' .. s:gsub('"', '""') .. '"' end

function phase_gen()
	rows = tree(lcg(3), P.n)
	local o = { 'id,name,price,tags,first,last,age,active' }
	for _, r in ipairs(rows) do
		o[#o + 1] = table.concat({ r.id, q(r.name), r.price, q(table.concat(r.tags, ';')), r.owner.first, q(r.owner.last .. ', "x"'), r.owner.age, tostring(r.active) }, ',')
	end
	csv = table.concat(o, '\n') .. '\n'
	emit('csv', #csv, H(csv))
end

function phase_parse()
	local t, headers = ftcsv.parse(csv, ',', { loadFromString = true })
	rows = t
	emit('parse', #t, table.concat(headers, '|'), H(canon(t)))
	local sum = 0
	for _, r in ipairs(t) do sum = sum + tonumber(r.price) end
	emit('sum', sum)
end

function phase_encode()
	local out = ftcsv.encode(rows, ',', { fieldsToKeep = { 'id', 'name', 'price' } })
	emit('encode', #out, H(out))
	local again = ftcsv.parse(out, ',', { loadFromString = true })
	emit('again', #again, canon(again[1]), canon(again[#again]))
end

function phase_options()
	local t = ftcsv.parse(csv, ',', { loadFromString = true, headerFunc = string.upper, rename = { ID = 'key' } })
	emit('rename', t[1].key, t[2].NAME, #t)
	local u = ftcsv.parse('a;b;c\n1;2;3\n4;5;6\n', ';', { loadFromString = true, headers = false })
	emit('noheaders', canon(u))
	local d = ftcsv.parse('a\tb\n1\t2\n', '\t', { loadFromString = true })
	emit('tab', canon(d))
end
