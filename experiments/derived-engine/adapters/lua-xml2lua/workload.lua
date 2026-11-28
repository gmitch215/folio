local xml2lua = require 'xml2lua'
local handler = require 'xmlhandler.tree'

PHASES = { 'gen', 'parse', 'serialize', 'dom' }
local rows, xml, doc

local function esc(s) return (s:gsub('&', '&amp;'):gsub('<', '&lt;')) end

function phase_gen()
	rows = tree(lcg(3), P.n)
	local o = { '<?xml version="1.0" encoding="UTF-8"?>\n<catalog count="' .. #rows .. '">' }
	for _, r in ipairs(rows) do
		local tags = {}
		for i, t in ipairs(r.tags) do tags[i] = '<tag>' .. t .. '</tag>' end
		o[#o + 1] = '<item id="' .. r.id .. '" active="' .. tostring(r.active) .. '"><name>' .. esc(r.name) .. '</name><price>' .. r.price ..
			'</price><owner><first>' .. r.owner.first .. '</first><last>' .. r.owner.last .. '</last></owner>' .. table.concat(tags) .. '<!-- c --></item>'
	end
	o[#o + 1] = '</catalog>'
	xml = table.concat(o, '\n')
	emit('xml', #xml, H(xml))
end

function phase_parse()
	local h = handler:new()
	local parser = xml2lua.parser(h)
	parser:parse(xml)
	doc = h.root
	local items = doc.catalog.item
	emit('parse', #items, doc.catalog._attr.count, H(canon(doc)))
	local sum = 0
	for _, it in ipairs(items) do sum = sum + tonumber(it.price) end
	emit('sum', sum, items[1]._attr.id, items[#items].owner.first)
end

function phase_serialize()
	local out = xml2lua.toXml({ catalog = { item = { { name = 'a', price = 1 }, { name = 'b', price = 2 } }, title = 'x' } }, 'root')
	emit('serialize', #out)
	local sub = {}
	for i = 1, math.min(#doc.catalog.item, P.p) do sub[i] = doc.catalog.item[i] end
	local text = xml2lua.toXml({ item = sub }, 'catalog')
	emit('toXml', #text)
end

function phase_dom()
	local domh = require 'xmlhandler.dom'
	local h = domh:new()
	local parser = xml2lua.parser(h)
	parser:parse(xml)
	local function count(n)
		local c = 1
		for _, ch in ipairs(n._children or {}) do c = c + count(ch) end
		return c
	end
	emit('dom', count(h.root))
end
