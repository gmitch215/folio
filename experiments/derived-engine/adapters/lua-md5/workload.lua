local md5 = require 'md5'

PHASES = { 'gen', 'hash', 'stream' }
local msgs

function phase_gen()
	local r = lcg(3)
	msgs = {}
	for i = 1, P.n do msgs[i] = words(r, 1 + r() % 40) end
	emit('msgs', #msgs)
end

function phase_hash()
	local acc = {}
	for i, m in ipairs(msgs) do acc[i] = md5.sumhexa(m) end
	emit('hash', #acc, H(table.concat(acc, '\n')))
	local big = string.rep(table.concat(msgs, ' ', 1, math.min(#msgs, 50)), P.rep)
	emit('big', #big, md5.sumhexa(big))
	emit('known', md5.sumhexa(''), md5.sumhexa('The quick brown fox jumps over the lazy dog'))
end

function phase_stream()
	local m = md5.new()
	for i = 1, math.min(#msgs, P.p) do m:update(msgs[i]) end
	emit('stream', md5.tohex(m:finish()))
	local raw = {}
	for i = 1, math.min(#msgs, P.p) do raw[i] = #md5.sum(msgs[i]) end
	emit('raw', #raw, raw[1])
end
