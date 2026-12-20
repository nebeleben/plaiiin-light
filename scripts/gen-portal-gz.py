#!/usr/bin/env python3
"""Packs a portal file (HTML, CSS, JS) for embedding in the firmware.

The lamp serves its pages gzip-compressed (Content-Encoding: gzip): stored
plain they took 190 KB of the image, packed about 60 KB. A page still gets
its <meta> tags and the auth script put in before </head> on every request
(send_page() in main/http_server.c), so the compressed stream is cut there:

    head   gzip header + the deflate data up to </head>, ended with a full
           flush: byte-aligned, and nothing after it refers back into it
    (the lamp puts one stored deflate block with its own bytes here)
    tail   the deflate data from </head> on, with the final block

and the lamp writes the gzip trailer (CRC-32 and length of the whole page)
itself. For that the file starts with what it needs, all little endian:

    "PLGZ"
    u32 head_len, tail_len       bytes of the two compressed parts
    u32 head_plain, tail_plain   bytes they unpack to
    u32 crc_head, crc_tail       CRC-32 of each part's plain bytes
    u32 shift[32]                the CRC of what precedes the tail, carried
                                 over tail_plain bytes: XOR shift[i] for
                                 every set bit i, then XOR crc_tail

A file without </head> (CSS, JS) is all head, with an empty tail.

Usage: gen-portal-gz.py <source> <output>
"""
import gzip
import struct
import sys
import zlib

GZIP_HEADER = bytes([0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 2, 0xFF])   # deflate, no name, mtime 0
MARK = b"</head>"
ONES = 0xFFFFFFFF


def pack(plain: bytes) -> bytes:
    cut = plain.find(MARK)
    if cut < 0:
        cut = len(plain)
    a, b = plain[:cut], plain[cut:]
    co = zlib.compressobj(9, zlib.DEFLATED, -15)
    head = GZIP_HEADER + co.compress(a) + co.flush(zlib.Z_FULL_FLUSH)
    tail = co.compress(b) + co.flush(zlib.Z_FINISH)
    zeros = bytes(len(b))
    shift = [zlib.crc32(zeros, (1 << i) ^ ONES) ^ ONES for i in range(32)]
    return (b"PLGZ" + struct.pack("<6I", len(head), len(tail), len(a), len(b), zlib.crc32(a), zlib.crc32(b))
            + struct.pack("<32I", *shift) + head + tail)


def served(blob: bytes, extra: bytes) -> bytes:
    """What the lamp sends for this file, as send_page() builds it."""
    head_len, tail_len, head_plain, tail_plain, crc_head, crc_tail = struct.unpack_from("<6I", blob, 4)
    shift = struct.unpack_from("<32I", blob, 28)
    body = blob[156:]
    crc = crc_tail ^ _carried(zlib.crc32(extra, crc_head), shift)
    block = b"\x00" + struct.pack("<HH", len(extra), len(extra) ^ 0xFFFF) + extra if extra else b""
    return (body[:head_len] + block + body[head_len:head_len + tail_len]
            + struct.pack("<II", crc, (head_plain + len(extra) + tail_plain) & ONES))


def _carried(crc: int, shift) -> int:
    out = 0
    for i in range(32):
        if crc >> i & 1:
            out ^= shift[i]
    return out


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    plain = open(sys.argv[1], "rb").read()
    blob = pack(plain)
    # What the lamp will send must unpack to the page, with and without its own bytes.
    cut = plain.find(MARK)
    cut = len(plain) if cut < 0 else cut
    for extra in (b"", b'<meta name="plk-paired" content="true"><script>var x = 1;</script>'):
        want = plain[:cut] + extra + plain[cut:]
        if gzip.decompress(served(blob, extra)) != want:
            print(f"{sys.argv[1]}: the packed page does not unpack to the page", file=sys.stderr)
            return 1
    open(sys.argv[2], "wb").write(blob)
    return 0


if __name__ == "__main__":
    sys.exit(main())
