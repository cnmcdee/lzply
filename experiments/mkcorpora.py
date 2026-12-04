#!/usr/bin/env python3
"""Build deterministic benchmark corpora on the server. Sizes capped.
text: /usr/share/doc text files + common-licenses (English prose/docs)
code: /usr/include headers + this repo sources (C/Markdown)
bin:  ELF binaries from /bin, /usr/bin (executables)
mixed: round-robin 64KiB chunks of text+code+bin
rand: /dev/urandom control (incompressible)
"""
import os, glob, hashlib, random
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "corpora")
CAP = 8 * 1024 * 1024

def collect(patterns, cap, text_only=False):
    buf = bytearray()
    files = []
    for p in patterns:
        files += sorted(glob.glob(p, recursive=True))
    for f in files:
        try:
            if not os.path.isfile(f):
                continue
            with open(f, "rb") as fh:
                d = fh.read()
        except OSError:
            continue
        if text_only:
            try:
                d.decode("utf-8")
            except UnicodeDecodeError:
                continue
        buf += d
        if len(buf) >= cap:
            break
    return bytes(buf[:cap])

def write(name, data):
    p = os.path.join(OUT, name)
    with open(p, "wb") as fh:
        fh.write(data)
    print(name + ": " + str(len(data)) + " bytes sha256=" + hashlib.sha256(data).hexdigest()[:16])

text = collect(["/usr/share/doc/**/*", "/usr/share/common-licenses/*"], CAP, text_only=True)
write("text", text)
code = collect(["/usr/include/**/*.h", "/opt/lzply-exp-comp/*.c",
                "/opt/lzply-exp-comp/*.h", "/opt/lzply-exp-comp/*.md"], CAP)
write("code", code)
bins = []
for d in ("/bin", "/usr/bin"):
    for f in sorted(glob.glob(d + "/*")):
        try:
            with open(f, "rb") as fh:
                h = fh.read(4)
            if h[:4] == b"\x7fELF":
                bins.append(f)
        except OSError:
            pass
buf = bytearray()
for f in bins:
    with open(f, "rb") as fh:
        buf += fh.read()
    if len(buf) >= CAP:
        break
bindata = bytes(buf[:CAP])
write("bin", bindata)
parts = [text, code, bindata]
m = bytearray()
i = 0
while len(m) < CAP:
    for part in parts:
        off = (i * 65536) % max(1, len(part) - 65536)
        m += part[off:off + 65536]
        if len(m) >= CAP:
            break
    i += 1
write("mixed", bytes(m[:CAP]))
rnd = random.Random(1234).randbytes(4 * 1024 * 1024)
write("rand", rnd)
