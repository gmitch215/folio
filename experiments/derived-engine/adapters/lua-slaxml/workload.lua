local SLAXML = require 'slaxml'
local dom = require 'slaxdom'

PHASES = { 'gen', 'parse', 'dom' }
local rows, xml

local function esc(s) return (s:gsub('&', '&amp;'):gsub('<', '&lt;')) end

function phase_gen()
	rows = tree(lcg(3), P.n)
	local o = { '<?xml version="1.0"?>\n<catalog xmlns:x="urn:x" count="' .. #rows .. '">' }
	for _, r in ipairs(rows) do
		o[#o + 1] = '<item id="' .. r.id .. '" x:active="' .. tostring(r.active) .. '"><name>' .. esc(r.name) .. '</name><price>' .. r.price ..
			'</price><x:owner first="' .. r.owner.first .. '">' .. r.owner.last .. '</x:owner><!-- c ' .. r.id .. ' --><![CDATA[raw <' .. r.id .. '>]]></item>'
	end
	o[#o + 1] = '</catalog>'
	xml = table.concat(o, '\n')
	emit('xml', #xml, H(xml))
end

function phase_parse()
	local counts = { elements = 0, attrs = 0, text = 0, comments = 0, pis = 0 }
	local last = ''
	local parser = SLAXML:parser({
		startElement = function(name, nsURI) counts.elements = counts.elements + 1; last = name end,
		attribute = function(name, value) counts.attrs = counts.attrs + 1 end,
		text = function(text) counts.text = counts.text + #text end,
		comment = function(c) counts.comments = counts.comments + 1 end,
		pi = function(t, c) counts.pis = counts.pis + 1 end,
	})
	parser:parse(xml)
	emit('parse', canon(counts), last)
end

function phase_dom()
	local doc = dom:dom(xml, { stripWhitespace = true })
	local function count(n)
		local c = 1
		for _, ch in ipairs(n.kids or {}) do c = c + count(ch) end
		return c
	end
	emit('dom', count(doc), #doc.root.kids)
	local out = dom:xml(doc, { indent = 1 })
	emit('serialize', #out, H(out))
end
