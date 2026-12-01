#!/usr/bin/env python3
"""nodeflash.py — read or write a node's application flash through the Pico.

Opens the NODEFLASH context on one node (`nodeflash <id>`), reads or writes
its image with NODEFLASH_READ / NODEFLASH_PAGE records, and closes the context
(`nodeflash_end`), which restores the node's exclusion as it was. Records:
src/rp2350/core0/usb_protocol.h. env:nodeflash drives `write` from PlatformIO.

A write refuses a node whose bootloader id differs from --id, or whose type
differs from --type; with --backup it reads the committed image first. It
invalidates, writes the pages, commits with the folded CRC, and reads back.

Three checks on a read:
  * each NODEFLASH_DATA frame's CRC8;
  * NODEFLASH_READ_END's CRC-32 against the bytes received;
  * the node's own folded CRC (nodeflash_info) over the image read back:
    CRC-32 over id || APP_START (u32 LE) || the first `len` bytes.

Usage:
    python scripts/nodeflash.py --port COM8 --id 3 info
    python scripts/nodeflash.py --port COM8 --id 3 read backup.bin
    python scripts/nodeflash.py --port COM8 --id 3 write .pio/build/node3/firmware.hex \
        --type STEPPER --backup node3.bin

Requires: pyserial
"""
import argparse
import os
import struct
import sys
import time
import zlib

import serial

from node_console import read_defines, read_hex

APP_START = 0x0C00
PAGE = 512

DATA_MAGIC = 0xBF
READ_END_MAGIC = 0xAB
NACK_MAGIC = 0xBC
READ_MAGIC = 0xBE
PAGE_MAGIC = 0xBD
ACK_MAGIC = 0xAA
SEQRESET_MAGIC = 0xA8
ABORT_MAGIC = 0xA9
WINDOW = 2


def crc8(data):
    """include/common.h's: reflected, poly 0x8C, init 0, no final xor."""
    crc = 0
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ 0x8C if crc & 1 else crc >> 1
    return crc


class Pico:
    def __init__(self, port):
        self.s = serial.Serial(port, 115200, timeout=0.2)
        # Let start-up output (`ready`, …) and any stale reply drain first.
        quiet = time.time()
        while time.time() - quiet < 1.0:
            if self.s.read(256):
                quiet = time.time()
        self.s.reset_input_buffer()

    def command(self, line, timeout=5.0):
        """Send a text command; return its reply line."""
        self.s.write((line + "\n").encode())
        end = time.time() + timeout
        buf = b""
        while time.time() < end:
            buf += self.s.read(1)
            if buf.endswith(b"\n"):
                text = buf.decode(errors="replace").strip()
                buf = b""
                if text:
                    return text
        raise TimeoutError(f"no reply to {line!r}")

    def read_exact(self, n, timeout=5.0):
        end = time.time() + timeout
        out = b""
        while len(out) < n and time.time() < end:
            out += self.s.read(n - len(out))
        if len(out) < n:
            raise TimeoutError(f"short frame: {len(out)} of {n} bytes")
        return out

    def read_range(self, start, length):
        rec = bytes([READ_MAGIC]) + struct.pack("<II", start, length)
        self.s.write(rec + bytes([crc8(rec)]))
        image = bytearray()
        t0 = time.time()
        while True:
            m = self.read_exact(1, timeout=10.0)[0]
            if m == DATA_MAGIC:
                body = self.read_exact(4 + PAGE + 1)
                frame = bytes([m]) + body
                if crc8(frame[:-1]) != frame[-1]:
                    raise ValueError("DATA frame CRC8 mismatch")
                addr = struct.unpack_from("<I", frame, 1)[0]
                if addr != start + len(image):
                    raise ValueError(f"DATA out of order: 0x{addr:05x}")
                image += frame[5:5 + PAGE]
                print(f"\r  0x{addr:05x}  {len(image)}/{length} bytes", end="", flush=True)
            elif m == READ_END_MAGIC:
                body = self.read_exact(5)
                frame = bytes([m]) + body
                if crc8(frame[:-1]) != frame[-1]:
                    raise ValueError("READ_END CRC8 mismatch")
                crc = struct.unpack_from("<I", frame, 1)[0]
                dt = time.time() - t0
                print(f"\n  done in {dt:.2f} s ({len(image) / dt / 1024:.1f} KiB/s)")
                return bytes(image), crc
            elif m == NACK_MAGIC:
                reason, n = self.read_exact(2)
                text = self.read_exact(n + 1)[:-1].decode(errors="replace")
                raise RuntimeError(f"NACK 0x{reason:02x} {text}")
            else:
                continue   # a stray text byte

    def read_ack(self, timeout=5.0):
        """The next ACK's expected seq; raises on a NACK."""
        end = time.time() + timeout
        while time.time() < end:
            b = self.s.read(1)
            if not b:
                continue
            if b[0] == ACK_MAGIC:
                seq, _ = self.read_exact(2)
                return seq
            if b[0] == NACK_MAGIC:
                reason, n = self.read_exact(2)
                text = self.read_exact(n + 1)[:-1].decode(errors="replace")
                raise RuntimeError(f"NACK 0x{reason:02x} {text}")
        raise TimeoutError("no ACK")

    def write_pages(self, start, image):
        """Send `image` (a multiple of PAGE) as NODEFLASH_PAGE records, two
        outstanding; each is acked once the node has written it."""
        self.s.write(bytes([SEQRESET_MAGIC]))
        if self.read_ack() != 0:
            raise RuntimeError("SEQRESET not acked with 0")
        pages = len(image) // PAGE
        sent = acked = 0
        t0 = time.time()
        while acked < pages:
            while sent < pages and sent - acked < WINDOW:
                rec = bytes([PAGE_MAGIC, 0, sent & 0xFF]) + struct.pack("<I", start + sent * PAGE)
                rec += image[sent * PAGE:(sent + 1) * PAGE]
                self.s.write(rec + bytes([crc8(rec)]))
                sent += 1
            seq = self.read_ack()
            # The ACK is cumulative and 8-bit: advance to it.
            acked += (seq - acked) & 0xFF
            print(f"\r  0x{start + acked * PAGE:05x}  {acked}/{pages} pages", end="", flush=True)
        dt = time.time() - t0
        print(f"\n  done in {dt:.2f} s ({len(image) / dt / 1024:.1f} KiB/s, {dt / pages * 1000:.1f} ms/page)")


def folded_crc(node_id, image):
    prefix = bytes([node_id]) + struct.pack("<I", APP_START)
    return zlib.crc32(image, zlib.crc32(prefix))


def parse_info(line):
    if not line.startswith("ok "):
        raise RuntimeError(f"nodeflash_info: {line}")
    return dict(kv.split("=") for kv in line[3:].split())


def node_type(name):
    """A NODE_TYPE_* name (with or without the prefix) or a number."""
    try:
        return int(name, 0)
    except ValueError:
        types = read_defines("include/common.h", "NODE_TYPE_")
        key = name if name.startswith("NODE_TYPE_") else "NODE_TYPE_" + name.upper()
        if key not in types:
            raise SystemExit(f"unknown node type {name}")
        return types[key]


def load_image(path):
    """A .hex from the build, or a .bin from APP_START."""
    if path.lower().endswith(".hex"):
        return read_hex(path)
    return open(path, "rb").read()


def read(p, info, out, length=None):
    """Read the image to `out`; True if every check passed."""
    image_len = int(info["len"])
    length = length or image_len
    if not length:
        print("no committed image; pass --length")
        return False
    span = (length + PAGE - 1) // PAGE * PAGE
    print(f"reading 0x{APP_START:05x}..0x{APP_START + span:05x}")
    data, end_crc = p.read_range(APP_START, span)

    ok = True
    mine = zlib.crc32(data)
    print(f"READ_END crc 0x{end_crc:08x}, received 0x{mine:08x}:",
          "match" if mine == end_crc else "MISMATCH")
    ok &= mine == end_crc
    if info["valid"] == "1" and image_len <= len(data):
        folded = folded_crc(int(info["id"]), data[:image_len])
        want = int(info["crc"], 16)
        print(f"folded crc 0x{folded:08x}, node's 0x{want:08x}:",
              "match" if folded == want else "MISMATCH")
        ok &= folded == want
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    with open(out, "wb") as f:
        f.write(data[:length])
    print(f"wrote {length} bytes to {out}")
    return ok


def write(p, info, image):
    """Write and commit `image`, then read it back; True if it matches."""
    span = (len(image) + PAGE - 1) // PAGE * PAGE
    crc = folded_crc(int(info["id"]), image)
    print(f"writing {len(image)} bytes, folded crc 0x{crc:08x}")
    print("invalidate:", p.command("nodeflash_invalidate"))
    p.write_pages(APP_START, image + b"\xff" * (span - len(image)))
    r = p.command(f"nodeflash_commit {len(image)} 0x{crc:08x}", timeout=10.0)
    print("commit:", r)
    info = parse_info(p.command("nodeflash_info"))
    print("info:", info)
    data, _ = p.read_range(APP_START, span)
    same = data[:len(image)] == image
    print("read back:", "match" if same else "MISMATCH")
    return r == "ok" and info["valid"] == "1" and same


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", required=True)
    ap.add_argument("--id", type=int, required=True)
    sub = ap.add_subparsers(dest="action", required=True)
    sub.add_parser("info")
    rd = sub.add_parser("read")
    rd.add_argument("out", help="file for the image (.bin)")
    rd.add_argument("--length", type=lambda s: int(s, 0),
                    help="bytes from APP_START; default the committed image's")
    wr = sub.add_parser("write")
    wr.add_argument("image", help="the application image: .hex, or .bin from APP_START")
    wr.add_argument("--type", help="refuse unless the node is this NODE_TYPE_* (name or number)")
    wr.add_argument("--backup", metavar="FILE",
                    help="read the committed image to FILE first; skipped if there is none")
    args = ap.parse_args()

    image = load_image(args.image) if args.action == "write" else None
    p = Pico(args.port)
    print("state:", p.command("get state"))
    r = p.command(f"nodeflash {args.id}", timeout=10.0)
    print(f"nodeflash {args.id}:", r)
    if r != "ok":
        return 1
    try:
        print("state:", p.command("get state"))
        line = p.command("nodeflash_info")
        print("info:", line)
        info = parse_info(line)
        if args.action == "info":
            return 0
        if args.action == "read":
            return 0 if read(p, info, args.out, args.length) else 2

        if int(info["id"]) != args.id:
            print(f"refused: the bootloader's id is {info['id']}, not {args.id}")
            return 1
        if args.type is not None and int(info["type"]) != node_type(args.type):
            print(f"refused: node {args.id} is type {info['type']}, not {args.type}")
            return 1
        if args.backup:
            if info["valid"] != "1":
                print("backup skipped: no committed image")
            elif not read(p, info, args.backup):
                print("backup failed; nothing written")
                return 2
        return 0 if write(p, info, image) else 2
    finally:
        print("nodeflash_end:", p.command("nodeflash_end", timeout=10.0))
        print("state:", p.command("get state"))


if __name__ == "__main__":
    sys.exit(main())
