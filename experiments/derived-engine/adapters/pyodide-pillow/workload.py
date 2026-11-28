import hashlib
import io
import struct
import zlib
from PIL import Image

P = json.loads(PARAMS_JSON)
OPS = 0
RESULT = {}
PHASES = ['gen', 'decode', 'resize', 'convert', 'encode']


def hb(b):
	return hashlib.sha256(bytes(b)).hexdigest()


def chunk(tag, data):
	return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data) & 0xFFFFFFFF)


def phase_gen():
	global RAW, PNG, OPS
	n = P['dim']
	r = lcg(5)
	raw = bytearray(n * n * 3)
	for i in range(n * n):
		v = r()
		raw[3 * i] = v & 255
		raw[3 * i + 1] = (v >> 8) & 255
		raw[3 * i + 2] = (v >> 16) & 255
	RAW = bytes(raw)
	stride = n * 3
	body = b''.join(b'\x00' + RAW[y * stride:(y + 1) * stride] for y in range(n))
	PNG = (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', n, n, 8, 2, 0, 0, 0))
		+ chunk(b'IDAT', zlib.compress(body, 6)) + chunk(b'IEND', b''))
	OPS += n * n


def phase_decode():
	global IM, OPS
	IM = Image.open(io.BytesIO(PNG))
	IM.load()
	RESULT['decode'] = {'mode': IM.mode, 'size': list(IM.size), 'digest': hb(IM.tobytes())}
	OPS += IM.size[0] * IM.size[1]


def phase_resize():
	global OPS
	n = P['dim']
	down = IM.resize((n // 2, n // 2), Image.NEAREST)
	up = IM.crop((0, 0, 64, 64)).resize((128, 128), Image.NEAREST)
	box = IM.reduce(2)
	RESULT['resize'] = {'down': hb(down.tobytes()), 'up': hb(up.tobytes()), 'reduce': hb(box.tobytes())}
	OPS += n * n


def phase_convert():
	global GRAY, OPS
	GRAY = IM.convert('L')
	rgba = IM.convert('RGBA')
	RESULT['convert'] = {'gray': hb(GRAY.tobytes()), 'rgba': hb(rgba.tobytes()), 'bands': list(rgba.getbands())}
	OPS += P['dim'] * P['dim'] * 2


def phase_encode():
	global OPS
	out = {}
	for fmt in ('PNG', 'BMP'):
		buf = io.BytesIO()
		IM.save(buf, format=fmt)
		back = Image.open(io.BytesIO(buf.getvalue()))
		back.load()
		out[fmt.lower()] = hb(back.tobytes())
	buf = io.BytesIO()
	IM.save(buf, format='JPEG', quality=90)
	jp = Image.open(io.BytesIO(buf.getvalue()))
	jp.load()
	out['jpeg'] = {'size': list(jp.size), 'mode': jp.mode, 'nonempty': len(buf.getvalue()) > 100}
	RESULT['encode'] = out
	OPS += P['dim'] * P['dim'] * 3
