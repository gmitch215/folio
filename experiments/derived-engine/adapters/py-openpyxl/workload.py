import io

from openpyxl import Workbook, load_workbook
from openpyxl.styles import Font, PatternFill

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'write', 'read', 'formulas']


def phase_gen():
	global ROWS, OPS
	ROWS = tree(lcg(61), P['n'])
	OPS += len(ROWS)


def phase_write():
	global RAW, OPS
	wb = Workbook()
	ws = wb.active
	ws.title = 'rows'
	ws.append(['id', 'name', 'price', 'tags', 'first', 'age', 'active'])
	bold = Font(bold=True)
	fill = PatternFill('solid', fgColor='FFFF00')
	for c in ws[1]:
		c.font = bold
		c.fill = fill
	for r in ROWS:
		ws.append([r['id'], r['name'], r['price'], ','.join(r['tags']), r['owner']['first'], r['owner']['age'], r['active']])
	ws2 = wb.create_sheet('sums')
	ws2['A1'] = '=SUM(rows!C2:C%d)' % (len(ROWS) + 1)
	ws2['A2'] = '=AVERAGE(rows!F2:F%d)' % (len(ROWS) + 1)
	buf = io.BytesIO()
	wb.save(buf)
	RAW = buf.getvalue()
	OPS += len(ROWS)


def phase_read():
	global OPS
	wb = load_workbook(io.BytesIO(RAW))
	ws = wb['rows']
	vals = [[c.value for c in row] for row in ws.iter_rows(min_row=1)]
	RESULT['dims'] = [ws.max_row, ws.max_column]
	RESULT['values'] = H(json.dumps(vals))
	RESULT['sheets'] = wb.sheetnames
	RESULT['header_bold'] = ws['A1'].font.bold
	OPS += ws.max_row


def phase_formulas():
	global OPS
	wb = load_workbook(io.BytesIO(RAW))
	RESULT['formulas'] = [wb['sums']['A1'].value, wb['sums']['A2'].value]
	wb2 = Workbook(write_only=True)
	w = wb2.create_sheet('wo')
	for r in ROWS:
		w.append([r['id'], r['price'] * 2])
	buf = io.BytesIO()
	wb2.save(buf)
	back = load_workbook(io.BytesIO(buf.getvalue()), read_only=True)
	tot = 0
	for row in back['wo'].iter_rows(values_only=True):
		tot += row[1]
	RESULT['write_only_total'] = round(tot, 4)
	OPS += len(ROWS)
