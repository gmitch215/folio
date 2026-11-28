# mirror of lib/js/gen.ts
def lcg(seed):
	x = [seed & 0xFFFFFFFF]

	def nxt():
		x[0] = (x[0] * 1664525 + 1013904223) & 0xFFFFFFFF
		return x[0] >> 8

	return nxt


def vocab(rng, n):
	out = []
	for _ in range(n):
		ln = 3 + (rng() % 6)
		out.append("".join(chr(97 + (rng() % 26)) for _ in range(ln)))
	return out


# result helpers shared by the workloads and the native golden scripts
def canon(result):
	import json
	return json.dumps(result, sort_keys=True)


def sha(text):
	import hashlib
	return hashlib.sha256(text.encode()).hexdigest()


def tiled(n, seed=1):
	rng = lcg(seed)
	a = bytes(rng() & 255 for _ in range(4093))
	b = bytes(rng() & 255 for _ in range(4099))
	ra = (a * (n // 4093 + 1))[:n]
	rb = (b * (n // 4099 + 1))[:n]
	return (int.from_bytes(ra, "little") ^ int.from_bytes(rb, "little")).to_bytes(n, "little")


def corpus(n, seed=7):
	rng = lcg(seed)
	words = vocab(rng, 256)
	parts = []
	ln = 0
	while ln < n:
		w = words[rng() % 256]
		parts.append(w)
		ln += len(w) + 1
	return " ".join(parts)[:n].encode()
