# Node update

**Checked against `0bb8b6e`.** To see what may have changed since:

```bash
git diff 0bb8b6e -- scripts/nodeflash.py scripts/pio/nodeflash.py .vscode/tasks.json src/rp2350/core0/ops/nodeflash.cpp src/rp2350/core0/ops/nodeflash.h src/rp2350/core0/cmd/nodeflash.cpp src/rp2350/core0/ops/bus.cpp src/rp2350/core1/rpc_server.cpp src/node_boot/
```

Commands, replies and code names are written as the
[notation](../README.md#notation) says.

A node update replaces a node's application with a new build, over the bus,
while the node stays wired in. The node's bootloader does the writing; the
controller passes the pages through to it; a script on the PC sends them.
No UPDI adapter is involved, and the web host isn't either.

The script is `scripts/nodeflash.py`. PlatformIO runs it from the env
`nodeflash`, one node at a time ([firmware build](firmware-build.md),
Upload); it also runs on its own, with any image. While it runs it holds the
controller's USB port, so nothing else talks to the controller.

## 1. The path

```text
PC script ──USB──► Core 0 ──page op──► Core 1 ──RS485──► node bootloader
```

A page is 512 bytes, the node's flash page. Every stage passes whole pages,
and each guards its own hop:

| Stage | What it holds | Check |
| --- | --- | --- |
| The script | the image, cut into pages | builds each record's CRC8 |
| USB | a byte stream | USB's own per-packet CRC |
| Core 0 | two pages, one on the bus and one waiting | the record's CRC8 |
| Core 1 | one page, sent as chunks of 240, 240 and 32 bytes | the bus CRC8 per frame |
| The bootloader | one page buffer | its CRC-32 over the whole image, at commit |

The node's flash sets the pace, at about 35 ms a page written: the erase and
write take most of it, the bus a few milliseconds. USB moves a page in well
under a millisecond, so a deeper window than two pages would buy nothing. A
read runs at about 48 KB/s. The records are in
[packets](../reference/packets.md#node-flash), how they cross the USB in
[wire](wire.md#10-node-flash) §10, the commands in
[commands](../reference/commands.md#node-flash), and what Core 0 and Core 1
do with them in [bus](bus.md) §6, Node flash.

## 2. One update

`nodeflash.py --id <N> write <image>` runs these steps, each a command or
records over USB:

1. **Open** with `nodeflash <N>`. The controller must be IDLE or in ALARM;
   it excludes the node and puts it in its bootloader, and `get state`
   shows NODEFLASH ([controller](controller.md) §5).
2. **Identify** with `nodeflash_info`: the bootloader's id, version, type,
   and its trailer (whether an image is committed, its length and CRC).
3. **Refuse a wrong node.** The script stops if the bootloader's id isn't
   the one asked for, or, with `--type`, if its type differs. The PlatformIO
   targets always pass the env's `NODE_TYPE`, so a stepper build can't go
   onto a vacuum node.
4. **Back up**, with `--backup <file>`: a read of the committed image, its
   length from the trailer, checked as in §3. A node with no committed image
   is skipped; a backup that fails a check stops the update before
   anything is erased.
5. **Invalidate** with `nodeflash_invalidate`: the trailer is erased, so
   from here the node won't run an image until a new one is committed. The
   bootloader would also erase it at the first page written.
6. **Write** the pages, two in flight, after a `SEQRESET`. Each page is acked
   once the node has written it ([wire](wire.md#10-node-flash) §10).
7. **Commit** with `nodeflash_commit <len> <crc>`: the bootloader writes
   the trailer with that length and CRC, then checks it as at boot, by
   computing its own CRC over the written image. A mismatch leaves a trailer
   it rejects, and the commit answers `bad_crc`.
8. **Read back** the whole range and compare it with the image.
9. **Close** with `nodeflash_end`, whatever happened before.

The image is the build's `firmware.hex`, or a `.bin` that starts at the
application's first address, `APP_START` (`0x0C00`). A backup is such a
`.bin`, so it can be written back as it is.

## 3. What each CRC covers

* **The commit CRC** is CRC-32 over the node's id, then `APP_START` as four
  bytes little-endian, then the image. The script computes it and sends it;
  the bootloader computes it again over what it wrote. Folding in the id
  means an image committed for one node fails the check on another
  ([firmware build](firmware-build.md), Decisions). The bootloader checks
  the same CRC before it runs the image.
* **A read** ends with the controller's CRC-32 over the bytes it sent
  (`NODEFLASH_READ_END`), which the script compares with its own over what
  it received. When the node has a committed image, the script also
  computes the commit CRC over the first `len` bytes and compares it with
  the trailer's.
* **The read-back** after a write compares bytes, not CRCs.

## 4. After the update

The close puts the node's exclusion back as it was on open:

* **A node that was included** is included again, which runs the new
  application. If it was an axis's node, its axis is no longer mapped: the
  open excluded it, and including it doesn't map it. `unalarm` or
  `axes_map` maps it again.
* **A node that was excluded** stays excluded, in its bootloader, until a
  `bus_include` runs it.

## 5. When it fails

| What you see | Cause | The node after |
| --- | --- | --- |
| `nodeflash <N>:` with a timeout | the node isn't on the bus, or doesn't reach its bootloader | as it was; the context stayed closed |
| `refused:` | id or type differs | as it was; nothing erased |
| a `NACK 0x17` with an address and a bus result | the node refused a page or didn't answer | no committed image |
| `commit:` other than `ok` | the bootloader's CRC differs | no committed image |
| `read back: MISMATCH` | the flash holds other bytes than were sent | committed, but not what was sent |

A node left with no committed image stays in its bootloader. If it was
included, the close finds it down (`no_image`), which raises `F_BUS` and
puts the controller in ALARM. The update opens from ALARM, so running it
again is the recovery; it writes the whole image again, from the first page.

The PlatformIO targets stop at the first node that fails and print which
nodes were written; the nodes after it are untouched.

The context also closes on an `ABORT`, an e-stop, or 10 s without node-flash
traffic (`NODEFLASH_SILENCE_MS`), so a script that dies leaves at most one
node half-written.

## 6. Decisions

* **The script, not the web host.** The update is a fixed set of records
  with no schema to share, and the script already speaks it. A host
  implementation would add a second copy and make every node upload need
  the web package.
* **One node per context.** The controller tracks one target, and a script
  that dies leaves at most one node half-done. Several nodes are a loop in
  the script.
* **Build everything first, then write.** A build error stops a selection
  before any node is erased.
* **Stop at the first failure.** A half-updated machine is easier to reason
  about node by node than one with gaps scattered through it.
* **The id and type from the env, not the image.** Every `nodeN` env already
  names its id and type, and the bootloader reports both, so the image
  carries no metadata. The folded commit CRC catches a wrong id even when
  the script is run by hand.
* **Rewrite from the start, not resume.** A failed page leaves the trailer
  erased either way, and a whole image takes well under a second to send.

## 7. Code

* `scripts/nodeflash.py`: the update, a read, `info`
* `scripts/pio/nodeflash.py`: env `nodeflash`'s targets
* `.vscode/tasks.json`: the editor task for a selection
* `src/rp2350/core0/cmd/nodeflash.cpp`, `core0/ops/nodeflash.*`,
  `core0/ops/bus.cpp`: the context and its commands
* `src/rp2350/core1/rpc_server.cpp`: page ops on the bus
* `src/node_boot/`: the bootloader
