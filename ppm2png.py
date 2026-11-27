#!/usr/bin/env python3
import struct, sys, zlib

def read_ppm(path):
    with open(path, "rb") as f:
        data = f.read()
    assert data[:2] == b"P6", "not a P6 ppm"
    idx = 2
    vals = []
    while len(vals) < 3:
        while idx < len(data) and data[idx:idx+1].isspace():
            idx += 1
        if data[idx:idx+1] == b"#":
            while idx < len(data) and data[idx:idx+1] != b"\n":
                idx += 1
            continue
        start = idx
        while idx < len(data) and not data[idx:idx+1].isspace():
            idx += 1
        vals.append(int(data[start:idx]))
    idx += 1
    w, h, maxv = vals
    return w, h, data[idx:idx + w * h * 3]

def chunk(tag, payload):
    return tag + struct.pack(">I", len(payload)) + payload + struct.pack(">I", zlib.crc32(tag + payload) & 0xffffffff)

def write_png(path, w, h, rgb):
    rows = b"".join(b"\x00" + rgb[y*w*3:(y+1)*w*3] for y in range(h))
    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(rows, 9))
    png += chunk(b"IEND", b"")
    open(path, "wb").write(png)

for src in sys.argv[1:]:
    w, h, rgb = read_ppm(src)
    out = src[:-4] + ".png"
    write_png(out, w, h, rgb)
    print(out, w, h)
