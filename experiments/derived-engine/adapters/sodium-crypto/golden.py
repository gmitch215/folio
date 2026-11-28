#!/usr/bin/env python3
# native golden for sodium-crypto: blake2b-256, hmac-sha512-256 (libsodium crypto_auth) and sha512
# from python3 hashlib and hmac; run on paisley-park: python3 -I golden.py (writes golden/<size>.json)
import hashlib
import hmac
import json
import os
import sys

here = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(here, "..", "lib", "py"))
from gen import tiled  # noqa: E402

wl = json.load(open(os.path.join(here, "workload.json")))
key = bytes(range(32))
for size, p in wl["sizes"].items():
	lines = []
	for i in range(p["messages"]):
		n = 1024 + ((i * 7919) % (p["max_kib"] * 1024))
		m = tiled(n, 100 + i)
		lines.append("%d %d %s %s %s" % (
			i, n,
			hashlib.blake2b(m, digest_size=32).hexdigest(),
			hmac.new(key, m, hashlib.sha512).digest()[:32].hex(),
			hashlib.sha512(m).hexdigest()))
	text = "\n".join(lines) + "\n"
	h = hashlib.sha256(text.encode()).hexdigest()
	json.dump({"sha256": h, "messages": p["messages"], "max_kib": p["max_kib"]},
		open(os.path.join(here, "golden", size + ".json"), "w"))
	print(size, h)
