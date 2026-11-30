# Post-script for node_boot: link without the C startup and vector table
# (main.c supplies the startup); build_flags reach the linker only as -Wl.
# Upload refuses: a bootloader needs a node's id, so it goes on from nodeN.
Import("env")  # noqa: F821

env.Append(LINKFLAGS=["-nostartfiles"])  # noqa: F821

if "upload" in COMMAND_LINE_TARGETS:  # noqa: F821
    print("\nThe bootloader carries a node id: use Upload Bootloader on nodeN,")
    print("  pio run -e nodeN -t upload_bootloader\n")
    env.Exit(1)  # noqa: F821
