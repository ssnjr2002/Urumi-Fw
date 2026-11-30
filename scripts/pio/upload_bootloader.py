# Post-script for node_app: registers Upload Bootloader (`-t upload_bootloader`)
# on every nodeN. It builds node_boot (node_boot_dbg with the console on) with
# this node's custom_node_id as BOOT_NODE_ID and its NODE_TYPE as BOOT_NODE_TYPE, into this env's build folder, then
# over UPDI: chip erase and the bootloader, then this env's fuses (BOOTSIZE).
# The chip erase takes the application too: Upload puts it back.
import os
import re
import subprocess
import sys

Import("env")  # noqa: F821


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
    conf = os.path.join(env.PioPlatform().get_package_dir("tool-avrdude"), "avrdude.conf")
    cmd = ["avrdude", "-p", env.subst("$BOARD_MCU"), "-C", conf,
           "-c", env.subst("$UPLOAD_PROTOCOL"), "-P", port]
    if env.subst("$UPLOAD_SPEED"):
        cmd += ["-b", env.subst("$UPLOAD_SPEED")]
    cmd += ["-e", "-U", "flash:w:%s:i" % hex_path]
    print("Chip erase and bootloader on %s" % port)
    if env.Execute(" ".join('"%s"' % c if " " in c else c for c in cmd)):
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
