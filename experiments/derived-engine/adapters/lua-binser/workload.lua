local binser = require 'binser'

PHASES = { 'gen', 'serialize', 'deserialize', 'classes' }
local rows, blob

function phase_gen()
	rows = tree(lcg(3), P.n)
	emit('rows', #rows)
end

function phase_serialize()
	blob = binser.serialize(rows)
	emit('serialize', #blob)
	local parts = {}
	for i = 1, math.min(#rows, P.p) do parts[#parts + 1] = binser.serialize(rows[i].tags, rows[i].id, rows[i].name) end
	local n = 0
	for _, p in ipairs(parts) do n = n + #p end
	emit('parts', #parts, n, H(table.concat(parts)))
end

function phase_deserialize()
	local back, len = binser.deserialize(blob)
	emit('deserialize', len, canon(back) == canon(rows), H(canon(back)))
	local nums = {}
	local r = lcg(5)
	for i = 1, P.n do nums[i] = r() % 1000000 end
	local b2 = binser.serialize(nums, 'str', true, false, 12345678901)
	local v1, v2, v3, v4, v5 = binser.deserializeN(b2, 5)
	emit('scalars', #b2, H(canon(v1)), v2, v3, v4, v5)
end

function phase_classes()
	local Point = { __index = {} }
	local mk = function(x, y) return setmetatable({ x = x, y = y }, Point) end
	binser.registerClass(Point, 'Point')
	local pts = {}
	for i = 1, math.min(#rows, P.p) do pts[i] = mk(rows[i].id, rows[i].price) end
	local b = binser.serialize(pts)
	local back = binser.deserialize(b)
	local same = #back == #pts and getmetatable(back[1]) == Point and back[#back].y == pts[#pts].y
	emit('classes', #b, same)
end
