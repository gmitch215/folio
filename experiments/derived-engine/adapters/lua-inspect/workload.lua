local inspect = require 'inspect'

PHASES = { 'gen', 'inspect', 'options' }
local rows

function phase_gen()
	rows = tree(lcg(3), P.n)
	emit('rows', #rows)
end

function phase_inspect()
	local text = inspect(rows)
	emit('inspect', #text, H(text))
	local acc = {}
	for i = 1, #rows do acc[#acc + 1] = inspect(rows[i], { newline = '', indent = '' }) end
	emit('each', #acc, H(table.concat(acc, '\n')))
end

function phase_options()
	local sample = {}
	for i = 1, math.min(#rows, P.p) do sample[i] = rows[i] end
	local deep = inspect(sample, { depth = 1 })
	local filtered = inspect(sample, { process = function(item, path)
		if path[#path] == 'tags' then return nil end
		return item
	end })
	local mt = setmetatable({ x = 1 }, { __index = { y = 2 }, __tostring = function() return 'mt' end })
	local cyc = { 1, 2 }
	cyc[3] = cyc
	emit('options', #deep, H(deep), #filtered, H(filtered), inspect(mt), inspect(cyc))
	local keys = { [1] = 'a', [3] = 'c', x = 1, [true] = 2, [2.5] = 'f' }
	emit('keys', inspect(keys))
end
