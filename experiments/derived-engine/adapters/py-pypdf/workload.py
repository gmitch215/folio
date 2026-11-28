import io

import pypdf

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'read', 'merge', 'rewrite']


def make_pdf(pages):
	objs = []
	kids = []
	nobj = 2
	body = []
	for i, text in enumerate(pages):
		stream = 'BT /F1 11 Tf 40 760 Td 12 TL ' + ' '.join('(%s) Tj T*' % ln.replace('\\', '\\\\').replace('(', '\\(').replace(')', '\\)') for ln in text) + ' ET'
		cid, pid = nobj + 1, nobj + 2
		nobj += 2
		body.append((cid, '<< /Length %d >>\nstream\n%s\nendstream' % (len(stream), stream)))
		body.append((pid, '<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents %d 0 R /Resources << /Font << /F1 1 0 R >> >> >>' % cid))
		kids.append('%d 0 R' % pid)
	allobjs = [(1, '<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>'),
		(2, '<< /Type /Pages /Kids [%s] /Count %d >>' % (' '.join(kids), len(pages)))] + body
	allobjs.append((nobj + 1, '<< /Type /Catalog /Pages 2 0 R >>'))
	out = bytearray(b'%PDF-1.4\n')
	offs = {}
	for n, s in allobjs:
		offs[n] = len(out)
		out += ('%d 0 obj\n%s\nendobj\n' % (n, s)).encode('latin-1')
	x = len(out)
	out += ('xref\n0 %d\n0000000000 65535 f \n' % (nobj + 2)).encode()
	for n in range(1, nobj + 2):
		out += ('%010d 00000 n \n' % offs[n]).encode()
	out += ('trailer\n<< /Size %d /Root %d 0 R >>\nstartxref\n%d\n%%%%EOF\n' % (nobj + 2, nobj + 1, x)).encode()
	return bytes(out)


def phase_gen():
	global PDFS, OPS
	r = lcg(41)
	PDFS = []
	for k in range(P['docs']):
		pages = [[sentence(r) for _ in range(30)] for _ in range(P['pages'])]
		PDFS.append((pages, make_pdf(pages)))
	RESULT['bytes'] = sum(len(b) for _, b in PDFS)
	OPS += P['docs'] * P['pages']


def phase_read():
	global OPS
	texts = []
	for pages, raw in PDFS:
		rd = pypdf.PdfReader(io.BytesIO(raw))
		texts.append([p.extract_text() for p in rd.pages])
	RESULT['text'] = [sum(len(t) for d in texts for t in d), H(json.dumps(texts))]
	same = all(' '.join(' '.join(pg).split()) == ' '.join(t.split()) for (pages, _), d in zip(PDFS, texts) for pg, t in zip(pages, d))
	RESULT['roundtrip'] = same
	OPS += len(texts)


def phase_merge():
	global MERGED, OPS
	w = pypdf.PdfWriter()
	for _, raw in PDFS:
		w.append(pypdf.PdfReader(io.BytesIO(raw)))
	w.add_metadata({'/Title': 'merged', '/Author': 'l11'})
	buf = io.BytesIO()
	w.write(buf)
	MERGED = buf.getvalue()
	rd = pypdf.PdfReader(io.BytesIO(MERGED))
	RESULT['merged'] = [len(rd.pages), rd.metadata.title, H(' '.join(p.extract_text() for p in rd.pages))]
	OPS += len(rd.pages)


def phase_rewrite():
	global OPS
	rd = pypdf.PdfReader(io.BytesIO(MERGED))
	w = pypdf.PdfWriter()
	for i, p in enumerate(rd.pages):
		if i % 2 == 0:
			w.add_page(p)
	for p in w.pages:
		p.compress_content_streams()
		p.rotate(90)
	buf = io.BytesIO()
	w.write(buf)
	rd2 = pypdf.PdfReader(io.BytesIO(buf.getvalue()))
	RESULT['rewrite'] = [len(rd2.pages), rd2.pages[0].get('/Rotate'), H(' '.join(p.extract_text() for p in rd2.pages))]
	OPS += len(rd2.pages)
