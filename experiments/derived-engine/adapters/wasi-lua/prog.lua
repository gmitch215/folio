local DATA, SIZE = arg[1], arg[2]
local P = ({
	s = { corp = 2000000, nodes = 20000, edges = 100000, rec = 15000, lzw = 262144, sha = 1000000 },
	m = { corp = 6000000, nodes = 60000, edges = 300000, rec = 40000, lzw = 800000, sha = 3000000 },
})[SIZE]

local function mark(n) io.stdout:write('@@FOLIO:' .. n .. '\n'); io.stdout:flush() end
local function out(...) io.stdout:write(string.format(...), '\n') end

local seed
local function rnd(s) seed = (s or seed) ; seed = (seed * 16807) % 2147483647; return seed end

local function h32(s)
	local a, b = 0x811c9dc5, 0x1234567
	for i = 1, #s do
		local c = s:byte(i)
		a = ((a ~ c) * 16777619) & 0xffffffff
		b = (b * 31 + c) & 0xffffffff
	end
	return string.format('%08x%08x', a, b)
end

local function readn(n)
	local f = assert(io.open(DATA .. '/corpus.txt', 'rb'))
	local t = f:read(n)
	f:close()
	return t
end

local function t_words()
	local text = readn(P.corp)
	local cnt, n, lines, defs = {}, 0, 0, 0
	for w in text:gmatch('[%a_][%w_][%w_]+') do
		cnt[w] = (cnt[w] or 0) + 1
		n = n + 1
	end
	local keys = {}
	for k in pairs(cnt) do keys[#keys + 1] = k end
	table.sort(keys, function(a, b) if cnt[a] ~= cnt[b] then return cnt[a] > cnt[b] end return a < b end)
	for _ in text:gmatch('\n') do lines = lines + 1 end
	for _ in text:gmatch('\n%s*def%s+[%a_]') do defs = defs + 1 end
	local sub = text:gsub('%s+', ' ')
	out('words %d %d %s=%d %s=%d %d %d %d %s', n, #keys, keys[1], cnt[keys[1]], keys[2], cnt[keys[2]], lines, defs, #sub, h32(sub))
end

local function ser(v, buf)
	local t = type(v)
	if t == 'table' then
		if #v > 0 then
			buf[#buf + 1] = '['
			for i = 1, #v do
				if i > 1 then buf[#buf + 1] = ',' end
				ser(v[i], buf)
			end
			buf[#buf + 1] = ']'
		else
			local ks = {}
			for k in pairs(v) do ks[#ks + 1] = k end
			table.sort(ks)
			buf[#buf + 1] = '{'
			for i, k in ipairs(ks) do
				if i > 1 then buf[#buf + 1] = ',' end
				buf[#buf + 1] = string.format('%q:', k)
				ser(v[k], buf)
			end
			buf[#buf + 1] = '}'
		end
	elseif t == 'string' then buf[#buf + 1] = string.format('%q', v)
	elseif t == 'number' and math.type(v) == 'integer' then buf[#buf + 1] = tostring(v)
	else buf[#buf + 1] = string.format('%.6f', v) end
end

local function parse(s)
	local pos = 1
	local function ws() pos = s:find('%S', pos) or #s + 1 end
	local val
	function val()
		ws()
		local c = s:sub(pos, pos)
		if c == '[' then
			pos = pos + 1
			local r = {}
			ws()
			if s:sub(pos, pos) == ']' then pos = pos + 1 return r end
			repeat
				r[#r + 1] = val()
				ws()
				local d = s:sub(pos, pos)
				pos = pos + 1
			until d == ']'
			return r
		elseif c == '{' then
			pos = pos + 1
			local r = {}
			ws()
			if s:sub(pos, pos) == '}' then pos = pos + 1 return r end
			repeat
				ws()
				local k = val()
				ws()
				pos = pos + 1
				r[k] = val()
				ws()
				local d = s:sub(pos, pos)
				pos = pos + 1
			until d == '}'
			return r
		elseif c == '"' then
			local e = s:find('"', pos + 1, true)
			local str = s:sub(pos + 1, e - 1)
			pos = e + 1
			return str
		else
			local num = s:match('^-?[%d.]+', pos)
			pos = pos + #num
			if num:find('.', 1, true) then return tonumber(num) + 0.0 end
			return math.tointeger(tonumber(num))
		end
	end
	return val()
end

local function t_table()
	seed = 7
	local words = { 'alpha', 'beta', 'gamma', 'delta', 'omega', 'sigma', 'kappa', 'theta' }
	local recs = {}
	for i = 1, P.rec do
		local tags = {}
		for j = 1, rnd() % 5 do tags[j] = words[rnd() % 8 + 1] end
		recs[i] = { id = i, name = words[rnd() % 8 + 1] .. '-' .. (rnd() % 1000), score = (rnd() % 100000) / 8, tags = tags, nested = { a = rnd() % 50, b = { rnd() % 9, rnd() % 9, rnd() % 9 } } }
	end
	local buf = {}
	ser(recs, buf)
	local s = table.concat(buf)
	local back = parse(s)
	local buf2 = {}
	ser(back, buf2)
	local s2 = table.concat(buf2)
	assert(s == s2, 'roundtrip mismatch')
	out('table %d %s %d', #s, h32(s), #back)
end

local function t_graph()
	local n, m = P.nodes, P.edges
	seed = 5
	local adj = {}
	for i = 0, n - 1 do adj[i] = {} end
	for _ = 1, m do
		local a, b, w = rnd() % n, rnd() % n, 1 + rnd() % 100
		local la, lb = adj[a], adj[b]
		la[#la + 1] = { b, w }
		lb[#lb + 1] = { a, w }
	end
	local hd, hv, hn = {}, {}, 0
	local function push(d, v)
		hn = hn + 1
		local i = hn
		hd[i], hv[i] = d, v
		while i > 1 do
			local p = i // 2
			if hd[p] < hd[i] or (hd[p] == hd[i] and hv[p] < hv[i]) then break end
			hd[p], hd[i], hv[p], hv[i] = hd[i], hd[p], hv[i], hv[p]
			i = p
		end
	end
	local function pop()
		local d, v = hd[1], hv[1]
		hd[1], hv[1] = hd[hn], hv[hn]
		hd[hn], hv[hn] = nil, nil
		hn = hn - 1
		local i = 1
		while true do
			local l, r, s = 2 * i, 2 * i + 1, i
			if l <= hn and (hd[l] < hd[s] or (hd[l] == hd[s] and hv[l] < hv[s])) then s = l end
			if r <= hn and (hd[r] < hd[s] or (hd[r] == hd[s] and hv[r] < hv[s])) then s = r end
			if s == i then break end
			hd[s], hd[i], hv[s], hv[i] = hd[i], hd[s], hv[i], hv[s]
			i = s
		end
		return d, v
	end
	local dist, done = { [0] = 0 }, {}
	push(0, 0)
	while hn > 0 do
		local d, u = pop()
		if not done[u] then
			done[u] = true
			for _, e in ipairs(adj[u]) do
				local nd = d + e[2]
				if not dist[e[1]] or nd < dist[e[1]] then dist[e[1]] = nd push(nd, e[1]) end
			end
		end
	end
	local c, sum, far = 0, 0, 0
	for _, d in pairs(dist) do c = c + 1 sum = sum + d if d > far then far = d end end
	out('graph %d %d %d', c, sum, far)
end

local function t_lzw()
	local data = readn(P.lzw)
	local tab, nxt = {}, 256
	for i = 0, 255 do tab[string.char(i)] = i end
	local w, codes = '', {}
	for i = 1, #data do
		local c = data:sub(i, i)
		local wc = w .. c
		if tab[wc] then w = wc else
			codes[#codes + 1] = tab[w]
			tab[wc] = nxt
			nxt = nxt + 1
			w = c
		end
	end
	if w ~= '' then codes[#codes + 1] = tab[w] end
	local dt = {}
	for i = 0, 255 do dt[i] = string.char(i) end
	local nx = 256
	local prev = dt[codes[1]]
	local res = { prev }
	for i = 2, #codes do
		local k = codes[i]
		local e = dt[k] or (prev .. prev:sub(1, 1))
		res[#res + 1] = e
		dt[nx] = prev .. e:sub(1, 1)
		nx = nx + 1
		prev = e
	end
	assert(table.concat(res) == data, 'lzw mismatch')
	out('lzw %d %d %s', #data, #codes, h32(table.concat(codes, ',', 1, 1000)))
end

local K = {}
do
	local function frac(p) return math.floor(((p ^ (1 / 3)) % 1) * 2 ^ 32) end
	local n, c = 0, 2
	while n < 64 do
		local ok = true
		for d = 2, math.floor(math.sqrt(c)) do if c % d == 0 then ok = false break end end
		if ok then n = n + 1 K[n] = frac(c) end
		c = c + 1
	end
end
local function rotr(x, n) return ((x >> n) | (x << (32 - n))) & 0xffffffff end
local function sha256(msg)
	local H = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 }
	local len = #msg
	msg = msg .. '\128' .. string.rep('\0', (55 - len) % 64) .. string.pack('>I8', len * 8)
	for off = 1, #msg, 64 do
		local w = { string.unpack('>I4I4I4I4I4I4I4I4I4I4I4I4I4I4I4I4', msg, off) }
		for i = 17, 64 do
			local s0 = rotr(w[i - 15], 7) ~ rotr(w[i - 15], 18) ~ (w[i - 15] >> 3)
			local s1 = rotr(w[i - 2], 17) ~ rotr(w[i - 2], 19) ~ (w[i - 2] >> 10)
			w[i] = (w[i - 16] + s0 + w[i - 7] + s1) & 0xffffffff
		end
		local a, b, c, d, e, f, g, hh = table.unpack(H)
		for i = 1, 64 do
			local S1 = rotr(e, 6) ~ rotr(e, 11) ~ rotr(e, 25)
			local ch = (e & f) ~ ((~e) & g)
			local t1 = (hh + S1 + ch + K[i] + w[i]) & 0xffffffff
			local S0 = rotr(a, 2) ~ rotr(a, 13) ~ rotr(a, 22)
			local maj = (a & b) ~ (a & c) ~ (b & c)
			local t2 = (S0 + maj) & 0xffffffff
			hh, g, f, e, d, c, b, a = g, f, e, (d + t1) & 0xffffffff, c, b, a, (t1 + t2) & 0xffffffff
		end
		local v = { a, b, c, d, e, f, g, hh }
		for i = 1, 8 do H[i] = (H[i] + v[i]) & 0xffffffff end
	end
	return string.format(string.rep('%08x', 8), table.unpack(H))
end

local function t_sha()
	local text = readn(P.sha)
	out('sha256 %s %s', sha256(text), sha256('abc'))
end

mark('init')
t_words()
mark('words')
t_table()
mark('table')
t_graph()
mark('graph')
t_lzw()
t_sha()
mark('done')
