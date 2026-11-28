-- native golden for an l11 lua adapter: lua native.lua <adapter dir> <data dir> <size>... ; writes golden/<size>.out and .sha256
local adir, ddir = arg[1], arg[2]
local here = arg[0]:match('^(.*)/[^/]*$') or '.'
dofile(here .. '/common.lua')
local cfg = dofile(adir .. '/params.lua')
local function sha256(path)
	local p = io.popen('sha256sum ' .. path)
	local s = p:read('*l'):match('^%S+')
	p:close()
	return s
end
for i = 3, #arg do
	local size = arg[i]
	OUT = {}
	package.path = cfg.path:gsub('/src/', ddir .. '/src/') .. ';' .. package.path
	P = cfg[size]
	dofile(adir .. '/workload.lua')
	for _, name in ipairs(PHASES) do _G['phase_' .. name]() end
	local text = table.concat(OUT, '\n') .. '\n'
	os.execute('mkdir -p ' .. adir .. '/golden')
	local f = io.open(adir .. '/golden/' .. size .. '.out', 'wb')
	f:write(text)
	f:close()
	local g = io.open(adir .. '/golden/' .. size .. '.sha256', 'w')
	g:write(sha256(adir .. '/golden/' .. size .. '.out'), '\n')
	g:close()
	print(adir:match('[^/]*$'), size, #text, sha256(adir .. '/golden/' .. size .. '.out'):sub(1, 12))
end
