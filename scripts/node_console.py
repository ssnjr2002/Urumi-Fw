#!/usr/bin/env python3
"""node_console.py — drive a node from a PC, through its console or on the bus.

Speaks the bus frame, [id][cmd][len][payload][crc8], either way:
  * console (default): the node's console USART, 8N1 at 115200, on a node or
    bootloader built with its console on (-DNODE_DEBUG_CONSOLE);
  * --bus: a USB RS-485 adapter on the bus, 9-bit at 921600, the 9th bit set
    with mark parity.
Either way the node filters as on the bus: a frame for another id is ignored,
and a broadcast (--id 255) is never answered.

Commands are the CMD_ names from include/common.h, in lower case without the
prefix, with positional byte arguments:
    ping, get_type, node_status, enable, engage 0, servo_set 1 90, ...
These take multi-byte fields:
    boot_write <addr> <hex bytes...>     boot_read <addr> <n>
    boot_commit <length> <crc>
Two actions run several commands:
    flash [image]   enter the bootloader if needed, boot_invalidate, boot_write
                    the image, boot_commit, boot_run; image defaults to the
                    --env build's firmware.hex
    backup <file>   boot_read the committed image into a .bin file

--env nodeN takes the id (custom_node_id) and the image from platformio.ini.

Usage:
    python scripts/node_console.py --port COM10 --env node3 ping
    python scripts/node_console.py --port COM5 --bus --id 3 boot_info
    python scripts/node_console.py --port COM10 --env node3 flash
    python scripts/node_console.py --port COM10 --id 3        # interactive

Requires: pyserial
"""
import argparse
import configparser
import re
import struct
import sys
import time
import zlib
from pathlib import Path

try:
    import serial
except ImportError:
    sys.exit("pyserial not installed — run: pip install pyserial")

ROOT = Path(__file__).resolve().parent.parent


def read_defines(path, prefix):
    out = {}
    for m in re.finditer(r"#define\s+(%s\w+)\s+(0x[0-9A-Fa-f]+|\d+)" % prefix,
                         (ROOT / path).read_text(encoding="utf-8")):
        out[m.group(1)] = int(m.group(2), 0)
    return out


CMDS = {k[4:].lower(): v for k, v in read_defines("include/common.h", "CMD_").items()
        if not k.endswith(("_LEN", "_REPLY_LEN"))}
CMD_NAMES = {v: k for k, v in CMDS.items()}
NAKS = {v: k for k, v in read_defines("include/common.h", "NAK_").items()}
TYPES = {v: k for k, v in read_defines("include/common.h", "NODE_TYPE_").items()}
LAYOUT = read_defines("include/boot_layout.h", "")
APP_START = LAYOUT["APP_START"]
CHUNK = 128       # WRITE: four to a page
READ_CHUNK = 240


def crc8(data):
    c = 0
    for b in data:
        c ^= b
        for _ in range(8):
            c = (c >> 1) ^ 0x8C if c & 1 else c >> 1
    return c


class Link:
    def __init__(self, port, bus, timeout):
        if bus:
            self.ser = serial.Serial(port, 921600, parity=serial.PARITY_MARK, timeout=timeout)
        else:
            self.ser = serial.Serial(port, 115200, timeout=timeout)
        self.timeout = timeout

    def xfer(self, nid, cmd, payload=b"", timeout=None):
        """Sends one frame; returns (cmd, payload) of the reply, or None."""
        f = bytes([nid, cmd, len(payload)]) + bytes(payload)
        self.ser.reset_input_buffer()
        self.ser.write(f + bytes([crc8(f)]))
        self.ser.flush()
        if nid == 0xFF:
            return None
        self.ser.timeout = timeout or self.timeout
        # Skip to the reply's id: on the bus a stream byte comes first.
        while True:
            b = self.ser.read(1)
            if not b:
                return None
            if b[0] == nid:
                break
        head = b + self.ser.read(2)
        if len(head) < 3:
            return None
        rest = self.ser.read(head[2] + 1)
        frame = head + rest
        if len(rest) < head[2] + 1 or crc8(frame[:-1]) != frame[-1]:
            raise IOError("bad reply: " + frame.hex(" "))
        return frame[1], frame[3:-1]


def describe(reply):
    if reply is None:
        return "(no reply)"
    cmd, p = reply
    if cmd == CMDS["nak"] and len(p) == 2:
        return "NAK %s: %s" % (CMD_NAMES.get(p[0], hex(p[0])), NAKS.get(p[1], hex(p[1])))
    name = CMD_NAMES.get(cmd, hex(cmd))
    if cmd == CMDS["get_type"] and p:
        return "%s %s" % (name, TYPES.get(p[0], hex(p[0])))
    if cmd == CMDS["boot_info"] and len(p) == 12:
        return "%s id=%d version=%d image=%s length=%d crc=%08x type=%s" % (
            name, p[0], p[1], "valid" if p[2] else "none", *struct.unpack(">II", p[3:11]),
            TYPES.get(p[11], hex(p[11])))
    return ("%s %s" % (name, p.hex(" "))).strip()


def build_payload(verb, args):
    def num(s):
        return int(s, 0)
    if verb == "boot_write":
        return struct.pack(">I", num(args[0])) + bytes(int(x, 16) for x in args[1:])
    if verb == "boot_read":
        return struct.pack(">IB", num(args[0]), num(args[1]))
    if verb == "boot_commit":
        return struct.pack(">II", num(args[0]), num(args[1]))
    return bytes(num(a) & 0xFF for a in args)


def ok(reply, cmd):
    return reply is not None and reply[0] == cmd


def read_hex(path):
    """The image in an Intel hex file, from APP_START, as bytes."""
    mem, upper = {}, 0
    for line in Path(path).read_text().splitlines():
        if not line.startswith(":"):
            continue
        rec = bytes.fromhex(line[1:])
        n, addr, kind, data = rec[0], (rec[1] << 8) | rec[2], rec[3], rec[4:4 + rec[0]]
        if kind == 0:
            for i, b in enumerate(data):
                mem[upper + addr + i] = b
        elif kind == 4:
            upper = ((data[0] << 8) | data[1]) << 16
        elif kind == 2:
            upper = ((data[0] << 8) | data[1]) << 4
    if not mem or min(mem) < APP_START:
        raise ValueError("%s does not start at 0x%X" % (path, APP_START))
    end = max(mem) + 1
    return bytes(mem.get(a, 0xFF) for a in range(APP_START, end))


def enter_boot(link, nid):
    """Puts the node in its bootloader. Returns True if the application was running."""
    t = link.xfer(nid, CMDS["get_type"])
    if t is None:
        sys.exit("no reply from node %d" % nid)
    if t[1][:1] == bytes([TYPES_BY_NAME["NODE_TYPE_BOOT"]]):
        return False
    print("enter_boot:", describe(link.xfer(nid, CMDS["enter_boot"])))
    time.sleep(0.3)
    return True


def flash(link, nid, image_path):
    img = read_hex(image_path)
    crc = zlib.crc32(bytes([nid]) + struct.pack("<I", APP_START) + img) & 0xFFFFFFFF
    print("image %s: %d bytes, crc %08x" % (image_path, len(img), crc))

    enter_boot(link, nid)
    info = link.xfer(nid, CMDS["boot_info"])
    print(describe(info))
    if not ok(info, CMDS["boot_info"]) or info[1][0] != nid:
        sys.exit("not node %d's bootloader" % nid)

    if not ok(link.xfer(nid, CMDS["boot_invalidate"]), CMDS["boot_invalidate"]):
        sys.exit("boot_invalidate refused")
    t0 = time.time()
    for off in range(0, len(img), CHUNK):
        r = link.xfer(nid, CMDS["boot_write"],
                      struct.pack(">I", APP_START + off) + img[off:off + CHUNK], timeout=0.2)
        if not ok(r, CMDS["boot_write"]):
            sys.exit("boot_write 0x%X: %s" % (APP_START + off, describe(r)))
    print("wrote %d bytes in %.2f s" % (len(img), time.time() - t0))
    r = link.xfer(nid, CMDS["boot_commit"], struct.pack(">II", len(img), crc), timeout=2)
    print(describe(r))
    if not ok(r, CMDS["boot_commit"]):
        sys.exit("boot_commit refused")
    print(describe(link.xfer(nid, CMDS["boot_run"])))
    time.sleep(0.2)
    print(describe(link.xfer(nid, CMDS["get_type"])))


def backup(link, nid, path):
    was_running = enter_boot(link, nid)
    info = link.xfer(nid, CMDS["boot_info"])
    if not ok(info, CMDS["boot_info"]) or not info[1][2]:
        sys.exit("no committed image: %s" % describe(info))
    length = struct.unpack(">I", info[1][3:7])[0]
    data = b""
    for off in range(0, length, READ_CHUNK):
        n = min(READ_CHUNK, length - off)
        r = link.xfer(nid, CMDS["boot_read"], struct.pack(">IB", APP_START + off, n))
        if not ok(r, CMDS["boot_read"]):
            sys.exit("boot_read 0x%X: %s" % (APP_START + off, describe(r)))
        data += r[1][4:4 + n]
    Path(path).write_bytes(data)
    print("%d bytes to %s" % (len(data), path))
    if was_running:
        print(describe(link.xfer(nid, CMDS["boot_run"])))


TYPES_BY_NAME = {v: k for k, v in TYPES.items()}


def run(link, nid, tokens, image):
    verb = tokens[0].lower()
    if verb == "flash":
        return flash(link, nid, tokens[1] if len(tokens) > 1 else image)
    if verb == "backup":
        return backup(link, nid, tokens[1])
    if verb not in CMDS:
        raise ValueError("unknown command '%s' (known: %s, flash, backup)"
                         % (verb, ", ".join(sorted(CMDS))))
    payload = build_payload(verb, tokens[1:])
    timeout = 2 if verb == "boot_commit" else None
    print(describe(link.xfer(nid, CMDS[verb], payload, timeout)))


def env_facts(env):
    cfg = configparser.ConfigParser(interpolation=None, strict=False)
    cfg.read(ROOT / "platformio.ini", encoding="utf-8")
    sec = "env:" + env
    if sec not in cfg:
        sys.exit("no [%s] in platformio.ini" % sec)
    nid = int(cfg[sec]["custom_node_id"])
    return nid, str(ROOT / ".pio" / "build" / env / "firmware.hex")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--port", required=True)
    ap.add_argument("--bus", action="store_true", help="9-bit bus adapter, not the console")
    ap.add_argument("--id", type=lambda s: int(s, 0), help="node id, 255 to broadcast")
    ap.add_argument("--env", help="nodeN: its id and its build's image")
    ap.add_argument("--timeout", type=float, default=0.1, help="reply timeout, seconds")
    ap.add_argument("cmd", nargs=argparse.REMAINDER)
    args = ap.parse_args()

    nid, image = args.id, None
    if args.env:
        env_id, image = env_facts(args.env)
        nid = env_id if nid is None else nid
    if nid is None:
        sys.exit("give --id or --env")

    link = Link(args.port, args.bus, args.timeout)
    if args.cmd:
        try:
            run(link, nid, args.cmd, image)
        except IndexError:
            sys.exit("error: %s needs more arguments" % args.cmd[0])
        except (ValueError, IOError) as e:
            sys.exit("error: %s" % e)
        return

    print("%s %s, node %d. Commands: CMD_ names in lower case, flash, backup. Ctrl-C quits."
          % (args.port, "bus" if args.bus else "console", nid))
    while True:
        try:
            line = input("node%d> " % nid).strip()
        except (EOFError, KeyboardInterrupt):
            print()
            break
        if line in ("quit", "exit"):
            break
        if line:
            try:
                run(link, nid, line.split(), image)
            except (ValueError, IOError, IndexError) as e:
                print("  error:", e)


if __name__ == "__main__":
    main()
