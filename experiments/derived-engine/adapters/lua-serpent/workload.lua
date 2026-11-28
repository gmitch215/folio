local serpent = require 'serpent'

PHASES = { 'gen', 'dump', 'reload', 'line' }
local rows, dumped

function phase_gen()
	rows = tree(lcg(3), P.n)
	emit('rows', #rows)
end

function phase_dump()
	dumped = serpent.dump(rows, { sortkeys = true, comment = false })
	local blk = serpent.block(rows, { sortkeys = true, comment = false, indent = '  ' })
	emit('dump', #dumped, H(dumped), #blk, H(blk))
end

function phase_reload()
	local ok, back = serpent.load(dumped)
	emit('load', ok, canon(back) == canon(rows), H(canon(back)))
	local fn = loadstring or load
	local copy = fn(dumped:gsub('^do local _=', 'return '):gsub('end$', ''))
	emit('direct', type(copy))
end

function phase_line()
	local acc = {}
	for i = 1, math.min(#rows, P.p) do
		acc[#acc + 1] = serpent.line(rows[i], { sortkeys = true, comment = false, nocode = true })
	end
	local cyc = { a = 1, b = { 2, 3 } }
	cyc.self = cyc
	cyc.b.up = cyc
	emit('line', #acc, H(table.concat(acc, '\n')))
	emit('cycle', serpent.line(cyc, { sortkeys = true, comment = false }))
end
