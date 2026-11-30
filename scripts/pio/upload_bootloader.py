# Post-script for node_app.
#
# Upload Bootloader (`-t upload_bootloader`), on every nodeN: builds node_boot
# (node_boot_dbg with the console on) with this node's custom_node_id as
# BOOT_NODE_ID and its NODE_TYPE as BOOT_NODE_TYPE, into this env's build
# folder, then over UPDI: chip erase and the bootloader, then this env's fuses
# (BOOTSIZE). The chip erase takes the application too: Upload puts it back.
#
# After Upload: the trailer, so the bootloader's RUN accepts the image. Written
# as CMD_BOOT_COMMIT would, over UPDI, with the CRC node_console.py computes.
import os
import re
import struct
import subprocess
import sys
import zlib

Import("env")  # noqa: F821


def _avrdude(env, port, ops):
    conf = os.path.join(env.PioPlatform().get_package_dir("tool-avrdude"), "avrdude.conf")
    cmd = ["avrdude", "-p", env.subst("$BOARD_MCU"), "-C", conf,
           "-c", env.subst("$UPLOAD_PROTOCOL"), "-P", port]
    if env.subst("$UPLOAD_SPEED"):
        cmd += ["-b", env.subst("$UPLOAD_SPEED")]
    return env.Execute(" ".join('"%s"' % c if " " in c else c for c in cmd + ops))


def _hex_record(addr, kind, data):
    b = bytes([len(data), (addr >> 8) & 0xFF, addr & 0xFF, kind]) + data
    return ":%s%02X" % (b.hex().upper(), (-sum(b)) & 0xFF)


def _upload_trailer(target, source, env):  # noqa: ARG001
    sys.path.insert(0, os.path.join(env.subst("$PROJECT_DIR"), "scripts"))
    import node_console as nc
    node_id = int(env.GetProjectOption("custom_node_id"))
    img = nc.read_hex(env.subst("$BUILD_DIR/${PROGNAME}.hex"))
    crc = zlib.crc32(bytes([node_id]) + struct.pack("<I", nc.APP_START) + img) & 0xFFFFFFFF
    addr = nc.LAYOUT["FLASH_SIZE"] - nc.LAYOUT["FLASH_PAGE_SIZE"]   # APP_TRAILER_ADDR
    page = struct.pack("<III", nc.LAYOUT["APP_TRAILER_MAGIC"], len(img), crc)
    records = [_hex_record(0, 4, struct.pack(">H", addr >> 16)),
               _hex_record(addr & 0xFFFF, 0, page),
               _hex_record(0, 1, b"")]
    text = "".join(r + "\n" for r in records)
    path = env.subst("$BUILD_DIR/trailer.hex")
    with open(path, "w") as f:
        f.write(text)
    print("Trailer: id %d, %d bytes, crc %08x" % (node_id, len(img), crc))
    if _avrdude(env, env.subst("$UPLOAD_PORT"), ["-D", "-U", "flash:w:%s:i" % path]):
        env.Exit(1)


def _upload_bootloader(target, source, env):  # noqa: ARG001
    node_id = int(env.GetProjectOption("custom_node_id"))
    flags = env.GetProjectOption("build_flags", "")
    flags = " ".join(flags) if isinstance(flags, list) else flags
    m = re.search(r"-DNODE_TYPE=(\w+)", flags)
    if not m:
        print("No -DNODE_TYPE in %s's build_flags" % env.subst("$PIOENV"))
        env.Exit(1)
    node_type = m.group(1)
    boot_env = "node_boot_dbg" if "-DNODE_DEBUG_CONSOLE" in flags else "node_boot"

    pio = [sys.executable, "-m", "platformio"]
    build_root = os.path.join(env.subst("$BUILD_DIR"), "boot")
    child = dict(os.environ,
                 PLATFORMIO_BUILD_FLAGS="-DBOOT_NODE_ID=%d -DBOOT_NODE_TYPE=%s" % (node_id, node_type),
                 PLATFORMIO_BUILD_DIR=build_root)
    print("Building %s with BOOT_NODE_ID=%d, BOOT_NODE_TYPE=%s" % (boot_env, node_id, node_type))
    if subprocess.call(pio + ["run", "-e", boot_env], env=child) != 0:
        env.Exit(1)
    hex_path = os.path.join(build_root, boot_env, "firmware.hex")

    env.AutodetectUploadPort()
    port = env.subst("$UPLOAD_PORT")
    print("Chip erase and bootloader on %s" % port)
    if _avrdude(env, port, ["-e", "-U", "flash:w:%s:i" % hex_path]):
        env.Exit(1)

    print("Fuses from %s" % env.subst("$PIOENV"))
    if subprocess.call(pio + ["run", "-e", env.subst("$PIOENV"), "-t", "fuses",
                              "--upload-port", port]) != 0:
        env.Exit(1)


env.AddCustomTarget(  # noqa: F821
    name="upload_bootloader",
    dependencies=None,
    actions=[_upload_bootloader],
    title="Upload Bootloader",
    description="Bootloader with this node's id, and the fuses, over UPDI",
)

env.AddPostAction("upload", _upload_trailer)  # noqa: F821
