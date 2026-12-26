#!/usr/bin/env python3
"""端末の models パーティションに書く 1 つのファイルを作る: chibi-tts と chibi-yomi の GGUF、words.tsv。

  make_models.py <chibi-tts-int4.gguf> <chibi-yomi-int4.gguf> <words.tsv> <out.bin>

形式: "CHB1", 個数(u32), (位置 u32, 長さ u32)×個数, 各ファイル（16 バイト境界）
"""
import struct
import sys

files = [open(p, "rb").read() for p in sys.argv[1:4]]
head = 8 + 8 * len(files)
offsets, pos = [], head
for f in files:
    pos = (pos + 15) // 16 * 16
    offsets.append(pos)
    pos += len(f)
out = bytearray(pos)
out[:8] = b"CHB1" + struct.pack("<I", len(files))
for i, (o, f) in enumerate(zip(offsets, files)):
    out[8 + 8 * i: 16 + 8 * i] = struct.pack("<II", o, len(f))
    out[o:o + len(f)] = f
open(sys.argv[4], "wb").write(out)
print(f"{sys.argv[4]}: {len(out)} bytes")
