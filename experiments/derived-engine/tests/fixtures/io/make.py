#!/usr/bin/env python3
# Generator for the byte-exact compressed fixtures in tests/fixtures/io (archives, CRX, base64, webc
# variants); needs Python's lzma, bz2 and compression.zstd (3.14). Not run by the gate. Run from that
# directory. The 7z fixture is made on the measurement host with `7z a` and is not written here.
import base64
import bz2
import gzip
import io
import lzma
import struct
import tarfile
import zipfile


def wasm(name: bytes) -> bytes:
    # magic, version 1, and one custom section named by `name`
    body = bytes([len(name)]) + name
    return b"\x00asm\x01\x00\x00\x00" + bytes([0]) + bytes([len(body)]) + body


A = wasm(b"a")
B = wasm(b"b")
C = wasm(b"c")
D = wasm(b"d")
E = wasm(b"e")
F = wasm(b"f")
G = wasm(b"g")


def zip_bytes(entries, symlinks=()):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as z:
        for name, data in entries:
            z.writestr(name, data)
        for name, target in symlinks:
            info = zipfile.ZipInfo(name)
            info.external_attr = (0o120777 << 16)
            z.writestr(info, target)
    return buf.getvalue()


def tar_bytes(entries, links=()):
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w") as t:
        for name, data in entries:
            info = tarfile.TarInfo(name)
            info.size = len(data)
            t.addfile(info, io.BytesIO(data))
        for name, target in links:
            info = tarfile.TarInfo(name)
            info.type = tarfile.SYMTYPE
            info.linkname = target
            t.addfile(info)
    return buf.getvalue()


def write(name, data):
    with open(name, "wb") as f:
        f.write(data)


write("raw.wasm", A)
write("bundle.zip", zip_bytes([("a/one.wasm", B), ("readme.txt", b"hello\n")]))

inner = zip_bytes([("deep.wasm", C)])
write("nested.tgz", gzip.compress(tar_bytes([("inner.zip", inner), ("note.txt", b"x")])))

write("tree.tar.xz", lzma.compress(tar_bytes([("t/x.wasm", D)])))

write("traversal.zip", zip_bytes([("../evil.wasm", A), ("ok.wasm", B)]))
write("symlink.tar", tar_bytes([("ok.wasm", B)], links=[("link", "/etc/passwd")]))
write("symlink.zip", zip_bytes([("ok.wasm", B)], symlinks=[("link", b"/etc/passwd")]))

b64 = base64.b64encode(E).decode()
write("base64.js", ("var m = \"" + b64 + "\";\nconsole.log(m.length);\n").encode())
uri = base64.b64encode(F).decode()
write("datauri.js", ("var u = 'data:application/wasm;base64," + uri + "';\n").encode())

zip_f = zip_bytes([("crx.wasm", F)])
pub = b"K" * 8
sig = b"S" * 4
crx = b"Cr24" + struct.pack("<I", 2) + struct.pack("<II", len(pub), len(sig)) + pub + sig + zip_f
write("crx2.crx", crx)
hdr = b"H" * 6
crx3 = b"Cr24" + struct.pack("<I", 3) + struct.pack("<I", len(hdr)) + hdr + zip_f
write("crx3.crx", crx3)

write("gz.wasm.gz", gzip.compress(G))

# conda: a .conda is a zip of two zstd-compressed tars; .tar.bz2 is the older layout
from compression import zstd  # Python 3.14

H = wasm(b"h")
I = wasm(b"i")
pkg_tar = zstd.compress(tar_bytes([("lib/h.wasm", H)]))
info_tar = zstd.compress(tar_bytes([("info/index.json", b"{}")]))
write("pkg.conda", zip_bytes([("pkg-1.tar.zst", pkg_tar), ("info-1.tar.zst", info_tar)]))
write("bzip.tar.bz2", bz2.compress(tar_bytes([("b/i.wasm", I)])))

# bombs: 8 MiB of zeros in a few kilobytes; the tests cap them at 1 MiB (4 MiB of output).
# bomb.7z is made on paisley with `7z a` from the same 8 MiB of zeros.
ZEROS = b"\0" * (8 << 20)
zb = io.BytesIO()
with zipfile.ZipFile(zb, "w", zipfile.ZIP_DEFLATED) as z:
    z.writestr("big.bin", ZEROS)
write("bomb.zip", zb.getvalue())
write("bomb.wasm.gz", gzip.compress(ZEROS))

# four archives deep: the zip at depth 3 is refused and counted; its wasm is never reached
lvl = zip_bytes([("c.wasm", C)])
for name in ("n0.zip", "n1.zip", "n2.zip"):
    lvl = zip_bytes([(name, lvl)])
write("nest4.zip", lvl)

# base64 with the wasm magic at byte offset 1 and 2 of the decoded stream
write("offset.js", ("var a = \"" + base64.b64encode(b"x" + A).decode() + "\";\n"
    "var b = \"" + base64.b64encode(b"xy" + A).decode() + "\";\n").encode())

# a zip whose central directory claims 1 KiB for the 8 MiB member: the listing sees 1 KiB
lie = bytearray(zb.getvalue())
struct.pack_into("<I", lie, lie.find(b"PK\x01\x02") + 24, 1024)
write("lie.zip", bytes(lie))

# webc variants cut from the real grep fixture: a truncated file, one flipped byte in the atom,
# and a flipped first byte of the CBOR index (offset 17: magic 8, tag 1, length 8)
grep = open("webc/grep-3.12.0-v3.webc", "rb").read()
write("webc/grep-truncated.webc", grep[:300000])
bad = bytearray(grep)
bad[len(bad) // 2] ^= 0xFF
write("webc/grep-corrupt-atom.webc", bytes(bad))
bad = bytearray(grep)
bad[17] = 0xFF
write("webc/grep-corrupt-index.webc", bytes(bad))
