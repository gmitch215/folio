-- shared by the l11 lua workloads: output list, fnv1a hash, Park-Miller generator, text generators
OUT = {}

function emit(...)
	local t = { ... }
	for i = 1, #t do t[i] = tostring(t[i]) end
	OUT[#OUT + 1] = table.concat(t, ' ')
end

-- 32 bit fnv-1a, hex
function H(s)
	s = tostring(s)
	local h = 2166136261
	for i = 1, #s do
		h = ((h ~ s:byte(i)) * 16777619) & 0xFFFFFFFF
	end
	return string.format('%08x', h)
end

function lcg(seed)
	local s = seed
	return function()
		local hi = s // 127773
		s = 16807 * (s % 127773) - 2836 * hi
		if s <= 0 then s = s + 2147483647 end
		return s
	end
end

WORDS = { 'alpha', 'beta', 'gamma', 'delta', 'omega', 'sigma', 'kappa', 'theta', 'lambda', 'zeta', 'river',
	'stone', 'cloud', 'forest', 'ember', 'harbor', 'signal', 'window', 'garden', 'bridge', 'copper', 'meadow' }

function words(r, n)
	local o = {}
	for i = 1, n do o[i] = WORDS[r() % #WORDS + 1] end
	return table.concat(o, ' ')
end

-- a list of records with strings, integers, nested tables and booleans (no floats, so text output is exact)
function tree(r, n)
	local rows = {}
	for i = 1, n do
		local tags = {}
		for j = 1, 1 + r() % 4 do tags[j] = WORDS[r() % #WORDS + 1] end
		rows[i] = {
			id = i - 1, name = words(r, 2), price = r() % 100000, tags = tags,
			owner = { first = words(r, 1), last = words(r, 1), age = 18 + r() % 60 },
			active = (r() & 1) == 1,
		}
	end
	return rows
end

-- deterministic text of the nested value, keys sorted
function canon(v)
	local t = type(v)
	if t == 'table' then
		local keys = {}
		for k in pairs(v) do keys[#keys + 1] = k end
		table.sort(keys, function(a, b) return tostring(a) < tostring(b) end)
		local o = {}
		for _, k in ipairs(keys) do o[#o + 1] = tostring(k) .. '=' .. canon(v[k]) end
		return '{' .. table.concat(o, ',') .. '}'
	elseif t == 'string' then
		return string.format('%q', v)
	end
	return tostring(v)
end
