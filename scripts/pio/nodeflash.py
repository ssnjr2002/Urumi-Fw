# Pre-script for env:nodeflash: node applications over the bus, through the
# Pico, with scripts/nodeflash.py. UPDI stays on nodeN's Upload.
#
# Targets (Project Tasks → nodeflash → Custom): Flash all, Flash node N for
# every env with a custom_node_id, and Flash selection for the ids in
# custom_nodes ("3", "1-3,6"). Each builds the selected nodeN envs first, then
# writes them one node at a time and stops at the first failure. A write
# refuses a node whose type differs from its env's -DNODE_TYPE.
#
# custom_backup = yes reads each node's committed image first, to
# .pio/nodeflash-backup/node<id>-<timestamp>.bin.
# NODEFLASH_NODES and NODEFLASH_BACKUP in the environment override
# custom_nodes and custom_backup (`pio run` has no option for them).
# The port: upload_port, --upload-port, or the one Raspberry Pi USB device.
import os
import re
import subprocess
import sys
import time

Import("env")  # noqa: F821
from SCons.Script import COMMAND_LINE_TARGETS  # noqa: E402

PICO_VID = 0x2E8A

ROOT = env.subst("$PROJECT_DIR")  # noqa: F821
CONFIG = env.GetProjectConfig()  # noqa: F821


def _nodes():
    """{id: (env name, NODE_TYPE suffix)} for every env with a custom_node_id."""
    out = {}
    for name in CONFIG.envs():
        section = "env:" + name
        if not CONFIG.has_option(section, "custom_node_id"):
            continue
        flags = CONFIG.get(section, "build_flags")
        flags = " ".join(flags) if isinstance(flags, list) else flags
        m = re.search(r"-DNODE_TYPE=NODE_TYPE_(\w+)", flags)
        out[int(CONFIG.get(section, "custom_node_id"))] = (name, m.group(1) if m else None)
    return dict(sorted(out.items()))


def _option(env, name, var, default):
    return (os.environ.get(var) or env.GetProjectOption(name, default)).strip()


def _parse(text):
    ids = []
    for part in filter(None, (p.strip() for p in text.split(","))):
        lo, _, hi = part.partition("-")
        ids += range(int(lo), int(hi or lo) + 1)
    return list(dict.fromkeys(ids))


def _port(env):
    port = env.subst("$UPLOAD_PORT")
    if port:
        return port
    from serial.tools import list_ports
    picos = [p.device for p in list_ports.comports() if p.vid == PICO_VID]
    if len(picos) != 1:
        print("nodeflash: %s; set upload_port or pass --upload-port"
              % ("no Pico found" if not picos else "several Picos: " + ", ".join(picos)))
        env.Exit(1)
    return picos[0]


def _flash(ids, env):
    nodes = _nodes()
    unknown = [i for i in ids if i not in nodes]
    if not ids or unknown:
        print("nodeflash: no env for node %s; known: %s"
              % (", ".join(map(str, unknown)) or "(none selected)", ", ".join(map(str, nodes))))
        env.Exit(1)
    for i in ids:
        if nodes[i][1] is None:
            print("nodeflash: no -DNODE_TYPE in %s's build_flags" % nodes[i][0])
            env.Exit(1)
    port = _port(env)
    backup = _option(env, "custom_backup", "NODEFLASH_BACKUP", "no").lower() in ("yes", "y", "true", "1")
    pio = [sys.executable, "-m", "platformio"]

    print("nodeflash: building %s" % ", ".join(nodes[i][0] for i in ids))
    for i in ids:
        if subprocess.call(pio + ["run", "-e", nodes[i][0]]) != 0:
            print("nodeflash: %s failed to build; nothing written" % nodes[i][0])
            env.Exit(1)

    stamp = time.strftime("%Y%m%d-%H%M%S")
    done = []
    for i in ids:
        name, kind = nodes[i]
        print("\nnodeflash: node %d (%s, %s) on %s" % (i, name, kind, port))
        cmd = [sys.executable, os.path.join(ROOT, "scripts", "nodeflash.py"),
               "--port", port, "--id", str(i), "write",
               os.path.join(env.subst("$PROJECT_BUILD_DIR"), name, "firmware.hex"),
               "--type", kind]
        if backup:
            cmd += ["--backup", os.path.join(ROOT, ".pio", "nodeflash-backup",
                                             "node%d-%s.bin" % (i, stamp))]
        rc = subprocess.call(cmd)
        if rc != 0:
            print("\nnodeflash: node %d failed (exit %d); stopped. Written: %s"
                  % (i, rc, ", ".join(map(str, done)) or "none"))
            env.Exit(1)
        done.append(i)
    print("\nnodeflash: written %s" % ", ".join(map(str, done)))


if not set(COMMAND_LINE_TARGETS) - {"upload", "buildprog"}:
    print("\nnodeflash builds nothing of its own: use its Custom targets (Flash all,")
    print("Flash node N, Flash selection), e.g. pio run -e nodeflash -t flash_node3\n")
    env.Exit(1 if "upload" in COMMAND_LINE_TARGETS else 0)  # noqa: F821

env.AddCustomTarget(  # noqa: F821
    name="flash_all", dependencies=None,
    actions=[lambda target, source, env: _flash(list(_nodes()), env)],
    title="Flash all", description="Every node's application, over the bus")

for _id, (_name, _) in _nodes().items():
    env.AddCustomTarget(  # noqa: F821
        name="flash_node%d" % _id, dependencies=None,
        actions=[lambda target, source, env, i=_id: _flash([i], env)],
        title="Flash node %d" % _id, description="%s's application, over the bus" % _name)

env.AddCustomTarget(  # noqa: F821
    name="flash_selection", dependencies=None,
    actions=[lambda target, source, env: _flash(_parse(_option(env, "custom_nodes", "NODEFLASH_NODES", "")), env)],
    title="Flash selection", description="The nodes in custom_nodes, over the bus")
