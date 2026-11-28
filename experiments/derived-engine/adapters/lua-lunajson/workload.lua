local lunajson = require 'lunajson'

PHASES = { 'gen', 'encode', 'decode', 'sax' }
local rows, text

local function jstr(s) return '"' .. s .. '"' end

-- json text with sorted keys, written by hand so the output does not depend on table iteration order
local function jrow(r)
	local tags = {}
	for i, t in ipairs(r.tags) do tags[i] = jstr(t) end
	return '{"active":' .. tostring(r.active) .. ',"id":' .. r.id .. ',"name":' .. jstr(r.name) .. ',"owner":{"age":' .. r.owner.age ..
		',"first":' .. jstr(r.owner.first) .. ',"last":' .. jstr(r.owner.last) .. '},"price":' .. r.price .. ',"tags":[' .. table.concat(tags, ',') .. '],"note":null,"x":-1.5e2,"u":"\\u00e9\\n"}'
end

function phase_gen()
	rows = tree(lcg(3), P.n)
	local o = {}
	for i, r in ipairs(rows) do o[i] = jrow(r) end
	text = '[' .. table.concat(o, ',\n') .. ']'
	emit('text', #text, H(text))
end

function phase_encode()
	local nums, strs = {}, {}
	local r = lcg(11)
	for i = 1, P.n do
		nums[i] = r() % 100000
		strs[i] = words(r, 2) .. '\t"q"\\'
	end
	local a = lunajson.encode(nums)
	local b = lunajson.encode(strs)
	local c = lunajson.encode({ { 1, 2, { 3, { 4, { 5 } } } }, 'x', true, false })
	emit('encode', #a, H(a), #b, H(b), c)
end

function phase_decode()
	local v = lunajson.decode(text)
	emit('decode', #v, H(canon(v)))
	local n = 0
	for _, row in ipairs(v) do
		if row.active then n = n + row.price end
	end
	emit('sum', n, v[1].u == '\u{e9}\n')
	local again = lunajson.decode(lunajson.encode(v[1].tags))
	emit('roundtrip', canon(again) == canon(v[1].tags))
end

function phase_sax()
	local counts = {}
	local depth, maxd = 0, 0
	local saxdec = require 'lunajson.sax'
	local cb = {
		startobject = function() depth = depth + 1; if depth > maxd then maxd = depth end; counts.o = (counts.o or 0) + 1 end,
		endobject = function() depth = depth - 1 end,
		startarray = function() depth = depth + 1; counts.a = (counts.a or 0) + 1 end,
		endarray = function() depth = depth - 1 end,
		key = function() counts.k = (counts.k or 0) + 1 end,
		string = function() counts.s = (counts.s or 0) + 1 end,
		number = function() counts.n = (counts.n or 0) + 1 end,
		boolean = function() counts.b = (counts.b or 0) + 1 end,
		null = function() counts.z = (counts.z or 0) + 1 end,
	}
	saxdec.newparser(text, cb).run()
	emit('sax', canon(counts), maxd)
end
