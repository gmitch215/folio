local yaml = require 'tinyyaml'

PHASES = { 'gen', 'parse', 'mixed' }
local rows, text

function phase_gen()
	rows = tree(lcg(3), P.n)
	local o = { 'items:' }
	for _, r in ipairs(rows) do
		o[#o + 1] = '  - id: ' .. r.id
		o[#o + 1] = '    name: "' .. r.name .. '"'
		o[#o + 1] = '    price: ' .. r.price
		o[#o + 1] = '    active: ' .. tostring(r.active)
		o[#o + 1] = '    owner:'
		o[#o + 1] = '      first: ' .. r.owner.first
		o[#o + 1] = '      age: ' .. r.owner.age
		o[#o + 1] = '    tags: [' .. table.concat(r.tags, ', ') .. ']'
	end
	text = table.concat(o, '\n') .. '\n'
	emit('text', #text, H(text))
end

function phase_parse()
	local t = yaml.parse(text)
	emit('parse', #t.items, H(canon(t)))
	local sum = 0
	for _, it in ipairs(t.items) do sum = sum + it.price end
	emit('sum', sum, t.items[1].name, t.items[#t.items].owner.first, #t.items[2].tags)
end

function phase_mixed()
	local doc = [[
defaults:
  retries: 3
  tags: [a, b, c]
prod:
  host: "example.org"
  multi: |
    line one
    line two
  folded: >
    one
    two
list:
  - 1
  - two
  - 3.5
  - null
  - ~
  - true
]]
	local acc = {}
	for i = 1, P.k do acc[#acc + 1] = canon(yaml.parse(doc .. 'n: ' .. i .. '\n')) end
	emit('mixed', #acc, H(table.concat(acc, '\n')))
end
