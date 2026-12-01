# Node bootloader: update DB32 nodes over the bus

**Closed.** Every branch is merged.

Current behaviour: `system/node-update.md` (and `system/nodes.md`,
`system/bus.md` for the bootloader and the bus); this plan records how it was
built.

Today every node is flashed over UPDI (`upload_protocol = serialupdi` in
`platformio.ini`); the application starts at address 0 and owns the chip, so
an update means walking the UPDI adapter to the board. This plan adds a small
bootloader to the AVR128DB32 nodes so the host can update them over RS-485,
through the Pico, with UPDI kept for first setup and recovery.

Prior art: [nodeflash](https://github.com/joginfrancis/nodeflash) (STM32
nodes, ESP32 gateway) — same shape, none of its flash code carries over.

Numbers marked ~ are estimates; branch 1 measures them.

## Scope

* **AVR128DB32 nodes only.** The ATtiny boards are removed from the repo
  (branch 2); their DB32 replacements are `node1`–`node8` (branch 2b).
* **Out of scope:** hot plugging the knife and BLTouch modules. This plan's
  wait-for-`RUN` boot gives it a clean attach path (a new module appears in its
  bootloader, is checked, updated if needed, then run and bound), but the
  electrical side and the presence poll get their own plan.
* **No A/B slots, no image archive.** A failed update leaves the node in its
  bootloader, still reachable. The fallback is `READ`: the host can read back
  an image before erasing it.

## Vocabulary

| Word | Means |
| --- | --- |
| bootloader | the program in the boot section; runs first after every reset |
| application | the node firmware, after the boot section |
| identity | the node id, compiled into the bootloader at a fixed address at the end of the boot section; written over UPDI only |
| trailer | the last application page: length, folded CRC-32, magic |
| folded CRC | `CRC32(identity ‖ start address ‖ image)` |
| bootloader mode | the node is in its bootloader, answering the bus |
| board facts | how a board is wired (driver, limit or Hall, polarity, laser, crystal) and whether its console is on: build flags of its `nodeN` env |
| `nodeN` | the env of one physical board: its type, board facts and `custom_node_id` |
| Upload Bootloader | `nodeN`'s custom target: fuses, bootloader and identity over UPDI; the console build when `nodeN` has the console on |
| `all_nodes` | the env whose **Upload** flashes every node over the bus |

## Decisions

### Ownership

| What | UPDI | Bootloader |
| --- | --- | --- |
| Application flash | yes | yes |
| EEPROM | yes | yes, if a node uses it |
| Boot section, identity included | yes | no: hardware-protected by `BOOTSIZE` |
| Fuses, lock bits | yes | no: software can't write them on the Dx |

Anything that could make a node unreachable on the bus is UPDI-only. The DB's
UPDI pin can't be fused off, so UPDI recovery is always possible with access
to the board.

### Clock

The bootloader runs from the internal oscillator only, at 24 MHz. Its clock is
independent of the application's: it only has to make 921 600 baud, and the
internal oscillator is on every board, whatever crystal (16, 20, 24 MHz, or
none) the application uses. Before jumping it returns the clock to its reset
state.

One source for every DB32 board; only the identity differs per node. Branch 1
measured its baud error against the bus; if the margin were too thin, the
fallbacks would be auto-baud or autotune against a 32 kHz crystal.

### Boot

After every reset the bootloader stays in bootloader mode until the controller
sends `CMD_BOOT_RUN`. It never jumps on its own, so nothing has to survive a
reset to keep it there: no magic word, no reserved RAM.

* **`CMD_BOOT_RUN`** checks the trailer and the folded CRC. Sent to one node,
  it acks, waits until the ack has left the USART and DE is released, then
  jumps; with no valid trailer or a failed CRC it NAKs and stays. Broadcast,
  it gets no reply.
* **The ack means "image valid, jumping",** not "running": the first ping the
  application answers confirms that. The application answers within
  milliseconds: the id blink leaves its `setup()`, and the bootloader has no
  LED (the pin differs between boards).
* **`CMD_ENTER_BOOT`** (application side) acks, then resets the chip; the node
  comes back in its bootloader and waits.
* **No crash counter on the node.** An application that crashes and resets
  lands in its bootloader and stays there; it runs again only if the
  controller sends `RUN`, so the controller counts (branch 4).
* **The bootloader leaves `RSTCTRL.RSTFR` set** (branch 1, Outcome). The GPRs
  can't carry anything across a reset: every reset clears them (datasheet
  §9.2.1, Table 14-1).

The controller's boot runs `bus_include` on each node it expects, which sends
that node `RUN` (branch 4a; this replaces a broadcast `RUN` at the end of the
sweep). `RUN` is also sent to one node after an update. A node never runs
without a controller, as today.

### Bus

The bootloader looks like a node to Core 1:

* same frame (`[id][cmd][len][payload][crc8]`, 9th bit set), software ID
  filtering (multiprocessor mode can't be used: nodes must hear stream bytes);
* answers `CMD_PING` and `CMD_GET_TYPE`, with a new node type for bootloader
  mode; NAKs every application command with a new reason, `NAK_IN_BOOTLOADER`,
  so the controller can tell "in bootloader" from "unknown command";
* ignores stream bytes, refuses engage, so it is never bound to a slot.

New commands, in `include/common.h`. `CMD_BOOT_*` are the bootloader's;
`CMD_ENTER_BOOT` is the application's. An application NAKs a `CMD_BOOT_*`
with `NAK_UNSUPPORTED`, as one built before this plan does; `CMD_GET_TYPE`
tells the host which program is answering.

| Command | Does |
| --- | --- |
| `CMD_ENTER_BOOT` | application side: ack, then software reset |
| `CMD_BOOT_INFO` | identity, bootloader version, trailer status, application CRC |
| `CMD_BOOT_INVALIDATE` | wipes the trailer, so `RUN` refuses until the next `COMMIT` |
| `CMD_BOOT_WRITE addr, data` | buffers a chunk; on a page's last chunk erases and writes the page, then acks; refuses addresses outside the application |
| `CMD_BOOT_COMMIT length, crc` | computes the folded CRC over flash; writes the trailer only on a match |
| `CMD_BOOT_READ addr, n` | reads a chunk back |
| `CMD_BOOT_RUN` | acks and jumps if the trailer and CRC are valid, else NAKs; broadcast allowed |

Command ranges (`system/bus.md` changes to match):

| Range | Honoured by |
| --- | --- |
| 0x01–0x0F | every node's core; only these and `CMD_BOOT_RUN` may be broadcast |
| 0x10–0x7F | one type each; values overlap between types |
| 0x80–0x8F | the bootloader (`CMD_BOOT_*`), and `CMD_ENTER_BOOT` in the application |
| 0x90–0xFE | reserved |

`CMD_GET_POS` (0x03), stepper-only inside the generic range, duplicates
`CMD_NODE_STATUS`; branch 3 removes it. Two core commands sit in the type
range and move: `CMD_NODE_STATUS` 0x22 → 0x03, `CMD_DATUM_SET` 0x23 → 0x0A.
Both sides take them from `common.h`, and the host doesn't send them; the
Pico and the nodes are flashed together in this branch anyway.

`len` is one byte, so `WRITE` and `READ` move chunks of up to ~240 bytes, not
whole 512-byte pages; the bootloader buffers a page.

### Checks

* **Host:** reads `INFO`, checks its id against the node the image was built
  for (`nodeN`'s `custom_node_id`) and refuses with a readable reason.
* **Node:** the folded CRC at `COMMIT` and at every boot. It trusts nothing the
  host says.
* A valid image with a bug passes every check; recovery is a power-cycle,
  which lands in bootloader mode.

### Pico

The Pico carries the host's update to the node, refused unless the machine is
idle (no stream, no job). The update loop lives on the host.

Flow control reuses the wire's existing patterns (`system/wire.md` §7, §9).

**Write: the job stream, with pages as records.**

* A record is one 512-byte page: seq, page address, data, CRC. The Pico
  splits it into bus chunks.
* Window of 16 pages, batched writes, cumulative ACK held back up to 8,
  resend from the oldest in flight; `SEQRESET` and `ABORT` as for jobs.
* **A page is ACKed once the node has acked it written**, not when the Pico
  takes it. An ACK means "in flash"; a NACK means this page failed on the
  node, now, with its address. The window keeps the bus busy, so this costs
  no speed, and the Pico holds no error past an ACK it sent.
* The bootloader erases each page just before writing it, so a resent page is
  harmless.
* `INFO`, `COMMIT`, `RUN` are single request and reply.

**Read: one request, pages streamed back.**

* The host sends `READ(start, length)`. The Pico pulls chunks from the node,
  retrying on the bus itself, and sends one frame per page, `CFG_DATA`-style
  (address, length, payload, CRC, read by count in the demux), then a done
  frame with a CRC-32 over the range, or a NACK.
* No window: USB is ~10× the bus and lossless, and the host always drains its
  input. The host checks order and CRCs, and re-requests only on a gap.
* New on the Pico: Core 0 sends a page only when the USB transmit buffer has
  room for all of it, otherwise on a later pass, never blocking.

A write is bound by the node's flash, ~4 s per 128 KB; a read by the bus,
~1.5 s (branch 1, Outcome).

### Identity

One byte at `0x0BF0`, the end of the boot section with `BOOTSIZE` 6, compiled
in from `BOOT_NODE_ID`. Branch 4a adds the node type beside it at `0x0BF1`,
from `NODE_TYPE`, for the bootloader's safe pin levels; `CMD_BOOT_INFO`
reports it. `0xFF` means no identity: erased flash reads it, an
unprovisioned `node_boot` defaults to it, and it is the broadcast address,
never a node's. No magic or check copy: nothing but UPDI writes the boot
section, and `CMD_BOOT_INFO` carries the bootloader's version.

With no identity the node answers nothing, on the bus or its console: it
matches only broadcasts, which are never answered. The bootloader refuses
`RUN`, broadcast included, and an application that reads `0xFF` leaves the bus
USART off. A silent node is checked over UPDI, which also fixes it.

### Consoles

Both consoles, the application's (`src/node/debug_console.cpp`) and the
bootloader's, carry binary frames over 8N1 on USART1: the bus frame,
`[id][cmd][len][payload][crc8]`, with no 9th bit. Each is a second front end to
its program's command handler, with the bus's CRC check and id filter: a
frame for another id is ignored, and a broadcast is never answered. The frame
code is shared in `include/`. `scripts/node_console.py` converts between what you type
and frames, so a plain serial terminal no longer drives a node. A console
frame ends at its length; a gap of 5 ms with no byte drops a partial one, so a
lost byte costs one frame. The bus keeps its 9th-bit framing, with no
timeout. On the bench
it plays the controller: it sends `RUN`, and reads and flashes a node with no
Pico.

* **No Arduino core:** the bootloader is its own program, with its own minimal
  USART code for both ports, not `Serial`.

### Codebase

```text
src/node/          the application, unchanged
src/node_boot/     the bootloader: boot decision, command handler, bus,
                   console, flash and CRC
include/           what both share: command numbers, frame, CRC-8,
                   identity address
```

The bootloader can't include `board/avr128db32/board.h` (it pulls in
`Arduino.h`); it defines its pins itself: the bus on PF0, PF1 and PF3, and
with the console on, USART1 on PC0 and PC1.

### Envs

```ini
[node_boot_base]   ; bare metal, toolchain-atmelavr, OSCHF 24 MHz, BOOTSIZE 6
[env:node_boot]       ; extends node_boot_base
[env:node_boot_dbg]   ; extends node_boot_base, -DBOOT_DEBUG_CONSOLE

[node_app]         ; avr128db_base, linked at 0xC00, upload_bootloader.py
[app_stepper]      ; node_app + stepper sources and NODE_TYPE (likewise
[app_vacuum]       ;   vacuum, knife); replaces today's type_* mixins
[app_knife]
[env:nodeN]        ; extends app_<type>: custom_node_id, board facts, f_cpu
[env:all_nodes]    ; AVR env, upload_protocol = custom: flashes every node
```

* **`node_app` sets `board_fuses.bootsize = 6` and `codesize = 0`,** so a
  fuse write from any node env keeps the boot section.
* **`nodeN` inherits its sources** from `app_<type>` and adds only board
  facts to `build_flags`. `extends` replaces a key, so each layer pastes its
  parent's value with `${…}`.
* **The console is a board fact:** `-DNODE_DEBUG_CONSOLE` in `nodeN`'s
  flags, on or off, with no separate debug env. `node_app` always compiles
  `debug_console.cpp`, which is empty without the flag. On, the node also
  takes commands from the USB-serial USART; the bus is unchanged. It can't be
  on with `NODE_HAS_SILENCE_TIMEOUT`.
* **`node_boot` and `node_boot_dbg`** hold the bootloader's settings and
  toolchain in one place, and give the editor its include paths. Their
  **Build** checks the bootloader and its size, with no identity
  (`BOOT_NODE_ID` defaults to `0xFF`). Their **Upload** refuses and points to
  `nodeN`.
* **Upload Bootloader** (`scripts/pio/upload_bootloader.py`, a post script of
  `node_app`) registers `upload_bootloader`. It runs `pio run -e node_boot`,
  or `node_boot_dbg` when `nodeN` has the console on, with
  `PLATFORMIO_BUILD_FLAGS=-DBOOT_NODE_ID=<custom_node_id>` and
  `PLATFORMIO_BUILD_DIR` in `nodeN`'s own folder, set only for that child
  process, then avrdude over UPDI: chip erase, `BOOTSIZE`, the bootloader. One
  board at a time: the UPDI clip moves.
* **Upload** on `nodeN` sends the application over the bus from branch 5.
  Until then it stays UPDI, with `upload_flags = -D` so the bootloader
  survives; `node_console.py` can also flash a node with its console on.
* **`all_nodes`:** General › **Upload** builds every `nodeN` and flashes each
  over the bus. A native env can't take a custom upload (its **Upload** runs
  the program it built), so `all_nodes` is an AVR env that builds a throwaway
  program first.
* **Scratch envs stay whole-chip:** linked at 0, UPDI with chip erase. A
  scratch upload erases bootloader, identity and application; **Upload
  Bootloader** then **Upload** puts the node back.

## Branches

### Branch 1: `bench/node-bootloader`

**Type:** bench. **Depends on:** nothing.

**Purpose:** pin the plan's estimates on one DB32 board:

* bootloader size, which sets `BOOTSIZE`;
* boot-time CRC over a full application;
* internal-oscillator baud error against the bus, cold and warm;
* page write time;
* the jump to an application linked after the boot section.

**Files:** `src/scratch/node_bootloader/`, its own scratch env in
`platformio.ini`, a script in `scripts/`.

**Status:** done at `253a936` (bench; the branch stays for re-running).

**Outcome.** Measured on a spare `db_node` (24 MHz crystal), console and
UPDI on one adapter, a CP2102N RS-485 adapter on the bus side. Envs
`bench_osc`, `bench_flash`, `bench_boot`, `bench_boot_app`, `bench_bus`.

| Measured | Result |
| --- | --- |
| OSCHF at 24 MHz vs the crystal, 25 °C, after 1 h on | −149 to +21 ppm (probe resolution 85 ppm) |
| Control: `OSCHFTUNE` ±16 | +6.3 % / −4.9 %, so the probe counts OSCHF |
| Page erase, 512 B | 1.02 ms avg, 1.03 ms max |
| Page write, 512 B, word by word | 14.4 ms avg, 14.6 ms max |
| CRC-32 over 128 KB | 733 ms (16-entry table), 1581 ms (bitwise) |
| Bootloader skeleton (clock, USARTs, CRC-8, CRC-32, erase, write, jump, console) | 1360 B, ~180 B of it the C startup |
| Jump to an application at 0x800 | works: timeout jumps, a key stays, the app takes the crystal |
| 9-bit echo at 921 600 on OSCHF, `BAUD` = 104 (0.16 %) | 50 880 words in 120 bursts of 16–1000 B, 9th bit set and clear: no errors |

Consequences for later branches:

* **Clock:** internal-oscillator-only holds at room temperature with a wide
  margin. Drift over temperature is unmeasured; the datasheet's figure stands.
* **`BOOTSIZE` = 4 (2 KB)**, application at 0x800. The skeleton already
  passes 1 KB; dropping the C startup (`-nostartfiles`) recovers ~180 B.
* **Updates are write-bound, not bus-bound:** ~15.4 ms per page, ~4 s per
  128 KB against ~1.5 s on the bus. The window of 16 pages hides the bus.
* **Boot-time CRC:** ~5.7 ms per KB with the 16-entry table, ~170 ms for a
  30 KB application. A 1 KB table cuts it about fourfold if that matters.
* **The bootloader must leave `RSTFR` set.** DxCore's `init_reset_flags()`
  (`cores/dxcore/main.cpp`) software-resets the chip when it reads 0, which
  loops bootloader → app → reset. It is a weak function the application could
  override instead.
* **Build:** the application is placed with
  `board_build.text_section_start`; `-Wl,--section-start` in `build_flags` is
  overridden. Fuses are set with `board_fuses.bootsize` / `.codesize`, written
  by `pio run -t fuses`; `fuse8` is not read. A bare (no framework) env needs
  `platform_packages = platformio/toolchain-atmelavr@~3.70300.0`; the
  platform's default toolchain has no DB device specs. An application upload
  needs `upload_flags = -D` so it doesn't erase the bootloader.
* **Not tested:** switching the 9th bit within one burst from the PC
  (frame then stream byte). Updates send only frames.

Unblocks branch 3 (with branch 2).

### Branch 2: `refactor/db32-nodes`

**Type:** refactor. **Depends on:** nothing; runs alongside branch 1.

**Purpose:** remove the ATtiny nodes. The DB32 stepper and vacuum boards
replace them. Before the removal, tag the last commit with them as
`archive/attiny-nodes-<yyyy-mm>` (the user creates the tag).

**Files:** the `attiny_base`, `attiny3226_base`, `node1`–`node4`,
`vac_node7`, `vac_node7_dbg` and `hello_serial0_tiny` envs in
`platformio.ini`; `src/node/board/attiny3224/`, `src/node/board/attiny3226/`;
ATtiny branches in `src/node/board/avr128db32/vacuum/vacuum.h`,
`src/node/types/vacuum/`, `src/scratch/hello_serial.cpp`,
`scripts/node_console.py`. **Docs:** `system/firmware-build.md`,
`system/nodes.md`, `README.md`.

**Status:** merged. Unblocks branch 3.

**Outcome:**

* Archived at `archive/attiny-nodes-2026-11` (`dea25b5`).
* `default_envs = none`: a native env whose pre-script
  (`scripts/pio/no_env.py`) stops plain `pio run` and asks for `-e <env>`.
  Added at the user's request; `AGENTS.md` says so.
* Not in the file list: `src/node/board/attiny3224/vacuum/vacuum.h` (an
  empty header, deleted with the folder), and the vacuum switch's
  `INPUT_PULLUP` branch in `vacuum.cpp`, which only the 3226 took. The
  unused `VAC_LED_*` macros went too. No DB32 build changed behaviour; the
  probe reply's TXC wait in `probe_slot.h` stays, with a new comment.
* `docs/homing.md` §6.2 and `docs/tool_probe.md` keep their ATtiny passages,
  marked historical.
* Out of scope: `system/firmware-build.md` (stamp `dd2cc69`) and
  `system/nodes.md` (`4924837`) were edited only for the ATtinys. Both have
  drifted far past their stamps, which were not moved; each needs a full
  check against its diff.

### Branch 2b: `refactor/node-envs`

**Type:** refactor. **Depends on:** branch 2.

**Purpose:** the application side of [Envs](#envs), without the bootloader:
`node_app`, `app_stepper`, `app_vacuum`, `app_knife` and `nodeN`, renamed
from `db_nodeN`, `vac_db_node7` and `knife_node8`. The console becomes a
board fact.
`NODE_ID` still comes from the build, set from `custom_node_id`, and the
application stays at address 0.

The `_dbg` envs go; the release envs are the correct board facts. Today
`db_node3_dbg` (TMC2660, no limit), `db_node4_dbg` (adds a laser) and
`db_node2_laser_dbg` (no limit) don't match theirs. Node 3 carries the laser.
No release build changes.

**Files:** `platformio.ini`. **Docs:** `system/firmware-build.md`,
`system/nodes.md`, and `AGENTS.md` and `README.md` where they name envs.

**Status:** merged. Unblocks branch 3.

**Outcome:**

* **`NODE_ID` is set in each `nodeN`,** not in `node_app`: `${this.…}`
  resolves against the section it is written in, so in `node_app` it looked
  for `custom_node_id` there and failed. Each node env carries
  `-DNODE_ID=${this.custom_node_id}`. Branch 3 drops the line when the id
  moves into the bootloader; its upload script reads `custom_node_id` from
  the env.
* **Release images unchanged:** `node1`–`node8` build byte-identical hex to
  `db_node1`–`db_node6`, `vac_db_node7` and `knife_node8`.
* **Out of scope:**
  * `firmware-build.md` says each flag is described in `AGENTS.md`; it
    isn't, anywhere.
  * The console could carry binary frames instead of ASCII hex, with
    `node_console.py` doing the conversion; the firmware would then share the
    bus's CRC check and drop its text parser.
  * `refactor/core-boundary` still holds ATtiny-era node sections and would
    conflict in `platformio.ini`.

### Branch 3: `feature/node-bootloader`

**Type:** feature. **Depends on:** branches 1, 2 and 2b.

**Purpose:** the bootloader in `src/node_boot/`, with and without its
console: the wait for `RUN`, the command handler with the bus as its front
end and the console as a second when on, `NAK_IN_BOOTLOADER`, the new commands and node
type in `include/common.h`, `CMD_ENTER_BOOT` in the application (and the id
blink gone from its `setup()`, and its console speaking binary frames), and the DB32
applications linked after the boot section. The identity moves into the boot
section: `NODE_ID` leaves the application build, which reads the id from the
bootloader's fixed address. `node_boot`, `node_boot_dbg` and Upload Bootloader
arrive. `CMD_GET_POS` goes, in a commit of its own: its handler, its line in
`common.h` and `node_console.py`'s `getpos`; nothing else sends it.
`CMD_NODE_STATUS` and `CMD_DATUM_SET` move into the generic range. Tested from the PC through
`scripts/node_console.py`, which learns to run, read and flash a node, before
the Pico can relay.

**Files:** `src/node_boot/`, `node_boot_base` and `node_app` in
`platformio.ini`, `scripts/pio/upload_bootloader.py`, `include/common.h`,
`src/node/`, `scripts/node_console.py`.
**Docs:** `system/nodes.md`, `system/bus.md`, `system/firmware-build.md`,
`reference/commands.md`, `reference/packets.md`.

**Vocabulary** (settled in Read):

| Name | Value | Payload | Reply |
| --- | --- | --- | --- |
| `CMD_ENTER_BOOT` | 0x80 | none | ack, then reset |
| `CMD_BOOT_INFO` | 0x81 | none | `[id][boot version][trailer ok][length u32][crc u32]` |
| `CMD_BOOT_INVALIDATE` | 0x82 | none | ack |
| `CMD_BOOT_WRITE` | 0x83 | `[addr u32][data…]` | ack |
| `CMD_BOOT_COMMIT` | 0x84 | `[length u32][crc u32]` | ack, or NAK |
| `CMD_BOOT_READ` | 0x85 | `[addr u32][n]` | `[addr u32][data…]` |
| `CMD_BOOT_RUN` | 0x86 | none | ack then jump, or NAK |

* **Multi-byte fields** are big-endian, as elsewhere on the bus.
* **No blanket erase:** one page erase and write is ~15 ms, inside the
  20 ms reply timeout; erasing the whole application is not. A resent page is
  erased and written again.
* **NAK reasons:** `NAK_IN_BOOTLOADER` 0x07 (an application command in the
  bootloader); `NAK_BOOT_BAD_CRC` 0x08 (`COMMIT` mismatch);
  `NAK_BOOT_NO_IMAGE` 0x09 (`RUN` without a valid trailer and CRC);
  `NAK_BOOT_NO_IDENTITY` 0x0A (`RUN` with identity 0xFF, seen only on the
  console). An address outside the application is `NAK_BAD_ARG`.
* **`NODE_TYPE_BOOT`** 0x04: `CMD_GET_TYPE` in bootloader mode.
* **`include/boot_layout.h`:** `BOOT_ID_ADDR` 0x0BF0, `BOOT_ID_NONE` 0xFF,
  `APP_START` 0x0C00, `FLASH_PAGE_SIZE` 512, `APP_TRAILER_ADDR` 0x1FE00 (the
  last page). Trailer: `[magic u32][length u32][crc u32]`.
* **`g_nodeId`:** the application's id, read from `BOOT_ID_ADDR` in
  `setup()` before interrupts; the bus filter and replies use it, and the
  `NODE_ID` macro goes.
* **`include/console_frame.h`:** the console parser, shared by both
  programs: a state struct and `console_frame_byte()`, which returns a frame
  once its length and CRC check. The bus framer stays in each RX ISR.
* **`node_console.py` commands** are the `CMD_` names in lower case without
  the prefix (`node_status`, `boot_invalidate`), read from `common.h`;
  arguments are positional. Multi-step actions are plain verbs: `flash
  <image>` (invalidate, write, commit, run) and `backup <file>`.
* **Backup before an update** is host policy (branch 5): the host reads the
  image first unless `INFO` shows no valid trailer.

**Status:** merged. Unblocks branch 4.

**Outcome:**

* **`BOOTSIZE` 6 (3 KB), not 4.** The bootloader is 2146 bytes, 2536 with its
  console, against 2032 below the id at 4. The identity is at `0x0BF0`, the
  application at `0x0C00`. Getting there took one bitwise CRC-8 (the table
  was compiled in twice) and `-nostartfiles`: `main.c` supplies a reset
  jump in `.vectors` (the linker puts `.progmem` before `.init`), and
  `scripts/pio/node_boot.py` passes the flag, since `build_flags` reach the
  linker only as `-Wl,`.
* **Settled here:** the folded CRC is CRC-32 over id ‖ `APP_START` as u32 LE
  ‖ image; the trailer is `[magic "URMI"][length][crc]`, little-endian; a
  `WRITE` into a valid image wipes the trailer first; chunks go in order
  within a page and `COMMIT` writes a final partial page; the image check
  runs at reset and after `COMMIT`, so `RUN` answers at once.
  `console_frame.h` leaves the CRC and id checks to the caller.
* **For branch 4:**
  * **Until the controller sends `RUN`, a node with this firmware never runs
    its application;** the boot sweep's make-safe gets `NAK_IN_BOOTLOADER`.
    Branch 4 must land before these nodes go on the machine.
  * **`COMMIT` takes ~6 ms per KB** (~730 ms for a full image): past the
    20 ms answer timeout, so the relay needs a longer one for it.
  * **`NODE_TYPE_BOOT` is not in the host's mirror** (`web/src/machine/
    schema.ts`).
  * `CMD_NODE_STATUS` is 0x03 and `CMD_DATUM_SET` 0x0A; the Pico takes them
    from `common.h`.
* **Bench,** on a spare node 3 board (older revision, off the machine):
  Upload Bootloader; the bootloader's answers and NAKs; a 5 KB image written
  over the bus in 0.67 s and 7 KB over the console in 1.14 s, read back
  matching; `RUN`, `ENTER_BOOT`, broadcast `RUN`; a frame for another id and
  a broadcast unanswered; a node with no identity silent to everything. The
  board was left with the console builds of both programs.
* **Docs:** `nodes.md`, `bus.md` and `firmware-build.md` describe the
  bootloader, but their stamps did not move: each page's diff also holds
  unchecked commits from before this branch (`45a21d7`'s comment pruning
  across 22 node files, the ATtiny removal). `commands.md` and `packets.md`
  are the USB protocol, which this branch doesn't touch.
* **Out of scope:** the node application has no watchdog (open question
  above). `node_console.py` replaces the bench's `bus.py`; neither the bus
  path nor the console needs the Pico.

Branch 4 was split in planning: 4a is how nodes join and leave the bus, which
the machine needs before these nodes go on it; 4b is the update relay.

### Branch 4a: `feature/pico-boot-sweep`

**Type:** feature. **Depends on:** branch 3.

**Purpose:** nodes join the bus only through `bus_include`, at boot and at
runtime; a node in its bootloader is recognised, never bound, and reported;
the bootloader drives its type's outputs safe.

**Node state.** Two independent flags per bus id:

| Flag | Set by | Cleared by |
| --- | --- | --- |
| `down` | a failed include; a node found in its bootloader at runtime | a successful include only |
| `excluded` | `bus_exclude`; at boot, every id not included | a successful include |

A node is **included** once an include succeeds. Only included nodes are
usable: the checks that today ask "does the config mark it present" ask "is it
included". **`F_BUS`** is a node that is down, not excluded, and `required`
or touched. It stays a held fault, but can now rise at runtime; when it rises,
what runs is torn down, as for an event fault. `down` replaces `mute`;
`touched` stays, as the set `stop` makes safe.

**`bus_include <id>`**, any id in range that is down or excluded; refused on an
included one. Only with the bus free, as `pingnode`.

1. `CMD_GET_TYPE`. If the application answers: make-safe, `CMD_ENTER_BOOT`,
   and `GET_TYPE` again must answer `NODE_TYPE_BOOT`.
2. `CMD_BOOT_RUN`, wait for the application, make-safe. Each wait pings
   until the expected program answers, up to a timeout measured on the bench.
3. Confirmed: included, `down` and `excluded` cleared. Otherwise down with a
   reason; an excluded id stays excluded. At most 3 `RUN`s per include.

Every include ends with a freshly started node, and proves the
bootloader-to-application path an update relies on.

**`bus_exclude <id>`**, an included or down node: make-safe, unbind, datum
void. Refused while a job or leg uses the node (the existing gate). It
succeeds even when the make-safe fails, as a dead node's will: a slot the node
held is then fenced, as a failed make-safe fences it today.

**Boot** (power-on and `reset`):

* `bus_include` on every node the config names, and on every touched node
  that was included;
* `CMD_ENTER_BOOT` to every touched node that was not included (a
  `NAK_IN_BOOTLOADER` confirms it is already there);
* every other id in range: excluded.

There is no broadcast `RUN`, and no late default map: an include that clears
`F_BUS` after boot leaves the map to `axes_map`.

**A node found reset:** a relay to an included node that gets
`NAK_IN_BOOTLOADER` answers `nak in_bootloader` and marks the node down with
`reset`; if it is required or touched, `F_BUS` rises and what runs stops. The
command is not retried: the restarted node has no datum, slot or energy, and a
retry would hide the reset. This replaces the plan's earlier idle auto-retry.
The relay only records it; the main loop's next pass raises the fault.
Include and boot expect this NAK and don't mark it.

**`unalarm`** runs `bus_include` on every node that holds `F_BUS`, before its
slot-map retry, so a recovered axis is bound again in the same command (it
still needs homing). A node whose include fails stays down with its new
reason; then `bus_exclude` is the way to run without it. There is no separate
"node reset" fault: `F_BUS` and `get down` carry it.

**Not caught:** a reset seen only by Core 1's own bus traffic (the estop
sweep, the probe leg's vacuum poll), or one between relays during a stream;
the datum witness catches the latter at the next leg end or bind.

**`get down`:** `<id>:<reason>,…`, empty when none, in `pos` style. Reasons:

| Reason | Means |
| --- | --- |
| `timeout` | no answer: absent, unplugged, or no identity |
| `no_image` | the bootloader NAKed `RUN` |
| `crash` | back in its bootloader after a good `RUN` |
| `reset` | found in its bootloader at runtime |
| `unsupported` | NAKed `ENTER_BOOT`: an application from before the bootloader |

`STATUS_RSP` does not change; it carries only the `F_BUS` bit. `excluded` and
`touched` keep their keys.

**Names:**

* `bus_include <id>`: `ok`, `err included`, `err bad_node`, `err estop`,
  `err down <reason>`. `bus_exclude <id> …`: `ok`, `err not_included`,
  `err bad_node`. Both are `K_CLEAR`: nothing running, no context.
* `ops/bus.h`: `busBoot()` (was `busSweep`), `busInclude(id)` returning a
  `BusDown` (`DOWN_NONE` = included), `busExclude(ids)`, `busTick()`, and
  `busDown()`, `busExcluded()`, `busIncluded()` (derived: neither down nor
  excluded), `busTouched()`, `busDownReason(id)`, `busDownText()`.
* `ipc/core1_rpc.*`: `rpcFinish` records a `NAK_IN_BOOTLOADER` per node;
  `rpcTakeResets(ids)` hands those over and clears them. `rpcResultText`
  prints `nak in_bootloader`.
* Include waits: `BUS_INCLUDE_WAIT_MS` (300), pinging every 20 ms.
* At boot, a wanted id whose include fails is down and not excluded, so a
  missing config node raises `F_BUS` as the sweep's mute did.

**Config:** `present` is renamed `required`, and decides `F_BUS` only.

**Safe pins.** The bootloader drove only the bus pins, leaving every output to
the board's resistors. Its first act becomes driving its type's outputs safe,
from a header next to the board headers (`src/node/board/avr128db32/`, out of
the Pico's reach); `node_make_safe()` applies the same levels.

* One set for every type is impossible: PD1 is the knife's oscillator output
  but a stepper's limit or Hall input, and PD6 is the stepper's EN (high is
  off) but the vacuum's servo 6 (low).
* So the node type joins the identity, at `0x0BF1`, compiled in from
  `NODE_TYPE`; `CMD_BOOT_INFO` reports it. An erased or unknown type drives
  nothing.
* The EN pin alone disables every driver: TMC2660's ENN cuts the power stage
  (its `toff(0)` is redundant), DRV8825 and DM542 are active low. The DM542's
  opto input polarity depends on the board's wiring: check it on the bench.
* Only resistors cover the microseconds between reset and the bootloader's
  first instructions.

**Files:** `src/rp2350/core0/ops/bus.*`, `cmd/axis.cpp`, `cmd/get.cpp`,
`cmd/table.h`, the `present` checks across `core0/ops/`, `controller/seq/`,
`data_plane.cpp` and `config/config_decode.*`; `src/node_boot/`, the safe-pin
header, `src/node/dispatch.cpp`, `include/common.h` (`CMD_BOOT_INFO`),
`include/boot_layout.h`, `platformio.ini` (the type for `node_boot`);
`core0/controller/cmd/unalarm.cpp`, `core0/ops/machine.*`,
`ipc/core1_rpc.*` (the excluded gate, the reset check);
`config/controller.jsonc`; `web/src/config/` (`required`, `NODE_TYPE_BOOT`),
`web/src/packets/status.ts` (`Fault.BUS`'s text). Only `node.present` is
renamed; `homing.present` and `workArea.present` mean an optional field is set.
**Docs:** `reference/commands.md`, `reference/packets.md` (wording),
`system/controller.md`, `system/bus.md`, `system/nodes.md`,
`system/config.md`.

**Bench:** a node in its bootloader with a meter on EN, laser, SSR and
oscillator, per type; include, exclude, and a reset found mid-session.

**Status:** merged. Unblocks branch 4b.

**Outcome:**

* **Deviations:**
  * **Include wait 300 ms**, not 1000: the bench measured 22 ms from the
    bootloader and 83 ms from the application.
  * **The binary config changes:** its key `present` is now `required`, so a
    Pico keeps failing with `F_CONFIG` until `uploadfs`. The fixtures were
    regenerated and `bad_power_absent` dropped.
  * **A power node needn't be `required`:** `checkPower` checks only the
    config's structure, and a down or excluded power node is refused with
    `TOOL_UNAVAILABLE` at each layer's `TOOL_HDR`, not only in preflight.
  * **Config-time checks stay on `required`:** `configSlotMap`,
    `configUnlockRange`, `layerHeadFits` and the host's tool checks. The
    runtime checks ask `busIncludes(id)`.
  * **Upload writes the trailer** (`scripts/pio/upload_bootloader.py`, after
    the application); without it a UPDI-flashed node sat in its bootloader
    with `no_image`.
  * **`bus_include` and `bus_exclude` are `K_CLEAR`;** `bus_exclude` was
    `any`.
* **For branch 4b:** `busInclude()` and the excluded gate in
  `ipc/core1_rpc.*` (`rpcSetExcluded()`, lifted per id while including) are
  what an update reuses to bring a node back once it is written.
* **Bench** (Pico on COM8, nodes 1–4 and 7 on this firmware): include,
  exclude and every reply error; `unsupported`, `no_image`, `timeout`;
  `reset` found by `nodestat` after a node reset, F_BUS rising at runtime
  and `unalarm` including the nodes again (43–86 ms); `bus_exclude` clearing
  F_BUS straight to IDLE; X, Y and A free by hand in the bootloader, an
  energised X going free when its node reset; `makesafe` de-energising X.
  Not benched: the vacuum's outputs in its bootloader (skipped), `crash`,
  F_BUS tearing down motion, a touched node not included at reset.
* **Out of scope:**
  * **Node 3's laser gate (PD2)** floats in the bootloader:
    `board_safe_pins()` drives a stepper's EN and STEP only.
  * **`enable` and `disable` answer `ok`** whatever the node answers
    (`cmd/axis.cpp`); `enable 1` to a node in its bootloader said `ok`.
  * **An old JSONC with `present`** loads silently as `required: true`;
    `load.ts` could refuse the retired key by name.
  * **`uploadfs` from a worktree** whose `web/node_modules` links to `main`'s
    makes pnpm offer to delete and reinstall that folder; set
    `pnpm_config_verify_deps_before_run=false`.
  * **Node 6** answers on the bus though the config leaves it out.
  * **A node reset is seen only at the next relay;** `pingnode` doesn't see
    it, since the bootloader answers `PING`.

### Branch 4b: `feature/pico-bus-passthrough`

**Type:** feature. **Depends on:** branch 4a.

**Purpose:** the host's update reaches the node through the Pico, as decided
under Pico above, refused unless idle.

**The path to the bus: page ops on the existing RPC.** Core 1 stays the
bus's only owner (`ipc/core1_rpc.h`); `RpcRequest` and `RpcReply` keep their
size.

* Two new ops, `RPC_OP_NODEFLASH_WRITE` and `RPC_OP_NODEFLASH_READ`, each one page. The
  page sits in a buffer shared by the two cores, safe because the context
  below holds the machine still and one transaction is in flight. The request
  carries the page address.
  * Write: Core 1 splits the page into `CMD_BOOT_WRITE` chunks and replies
    once the node acks the last one (written), or with its NAK.
  * Read: Core 1 pulls `CMD_BOOT_READ` chunks into the buffer, retrying on the
    bus itself, and replies when the page is full.
* A per-request timeout in `RpcRequest`, 0 meaning `RESPONSE_TIMEOUT_MS`, for
  `COMMIT`'s ~1 s. `INFO`, `ENTER_BOOT`, `INVALIDATE`, `COMMIT` and `RUN` stay
  `RPC_OP_NODE` calls.
* Core 0 holds two pages, one on the bus and one arriving; USB flow control
  holds the host back past that. This replaces the window of 16 under Pico
  above: the node's flash is the bottleneck, so a deeper window buys nothing.
* A separate path (Core 0 driving the bus while idle) was rejected: Core 1
  feeds the nodes' bus-silence timeout and carries estop and make-safe, and
  the bus is serial and the node blocks ~15 ms per page anyway, so it buys no
  speed.

**Vocabulary.** "Node flash" names the node's application flash as the
controller reaches it; "boot" stays the node's word (`CMD_BOOT_*`, the
bootloader) and the controller's start-up (`busBoot`), and "update" is left
out because, as a prefix, it reads as a verb.

| Thing | Name |
| --- | --- |
| Context, state | `CTX_NODEFLASH`, `STATE_NODEFLASH` (10), printed `NODEFLASH` |
| Text commands | `nodeflash <id>` opens; `nodeflash_info` (`CMD_BOOT_INFO`: `ok id= version= valid= len= crc= type=`); `nodeflash_invalidate`; `nodeflash_commit <len> <crc>`; `nodeflash_end` closes |
| USB records | `NODEFLASH_PAGE` (host → Pico: seq, address, 512 bytes, CRC8), `NODEFLASH_READ` (host → Pico: start, length), `NODEFLASH_DATA` (Pico → host: one page), `NODEFLASH_READ_END` (Pico → host: CRC-32 over the range) |
| NACK reason | `MSEG_NACK_NODE`: the node refused or didn't answer; the text gives the page address and the bus result |
| RPC | `RPC_OP_NODEFLASH_WRITE`, `RPC_OP_NODEFLASH_READ`, `RpcRequest.timeoutMs` (0 = `RESPONSE_TIMEOUT_MS`) |
| Shared | `nodeflashPages[2][512]`, `NODEFLASH_CHUNK` (240), `NODEFLASH_SILENCE_MS` |

* **Record layouts** (little-endian, CRC8 last over the bytes before it):

  | Record | Dir | Magic | Bytes | Layout |
  | --- | --- | --- | --- | --- |
  | `NODEFLASH_PAGE` | host → Pico | 0xBD | 520 | [1] 0, [2] seq, [3..6] addr, [7..518] data |
  | `NODEFLASH_READ` | host → Pico | 0xBE | 10 | [1..4] start, [5..8] length |
  | `NODEFLASH_DATA` | Pico → host | 0xBF | 518 | [1..4] addr, [5..516] data |
  | `NODEFLASH_READ_END` | Pico → host | 0xAB | 6 | [1..4] CRC-32 of the range |

  * 0xAB was the retired MicroSegment, host → Pico only; Pico → host never
    carried it.
  * A page's cumulative `MSEG_ACK` advances once the node has written it, so
    the host's window is two pages; a third with both slots busy gets
    `MSEG_NACK_FULL`. A node failure gets `MSEG_NACK_NODE` (0x17), the page
    waiting behind it is dropped, and the host goes back to the unacked seq.
  * A read is not sequenced: one `DATA` per page, then `READ_END`, or the
    `MSEG_NACK_NODE` NACK instead. Start and length are page-aligned.
  * `ABORT` inside the context drops the page in flight and closes it, as
    `nodeflash_end`.
* No `RUN` command: `nodeflash_end` restores the target's exclusion as it was
  on open. A target included on open goes back through the include path,
  which runs it; one excluded on open stays excluded, in its bootloader,
  until a `bus_include` runs it.
* **Gate:** `nodeflash <id>` from IDLE or ALARM with no context open; the
  other `nodeflash_*` commands and the `NODEFLASH_*` records inside the
  context only; `stop`, `get` and the other `K_ANY`/`K_READ` rows still
  admitted inside; bus reads (`nodestat`, `pingnode`, …) refused inside.
* The controller's start-up keeps showing ALARM: the loop isn't running
  during it, so no state would be read.

**The node-flash context.** A context, like
`CTX_PROBE`, so the command-kind gate holds every other activity off for its
length and `get state` shows it. It covers update and backup alike: the node
must be in its bootloader for either.

* **One node per context.** The host loops over nodes for `all_nodes`; the
  Pico tracks one target, and a host that dies leaves at most one node
  half-done.
* **Opens** with no context open and the state IDLE or ALARM. ALARM is the
  main case: a bad image leaves its node down (`no_image`), so F_BUS, so
  ALARM. Refused in JOB, HOMING, PROBING (a context is open), JOGGING,
  TRAVERSE (motion), and ESTOP (the sweep is not done; ALARM follows).
* **On open,** Core 0 records whether the target was excluded, then excludes
  it, which clears its F_BUS. Other faults stay; an update moves nothing.
* **The target is lifted from the RPC's exclusion mask** while the context is
  open, as `busInclude` does for its node (`rpcSetExcluded`); every other path
  still sees it excluded. No per-command exemption.
* **While open,** `bus_include` and `bus_exclude` naming the target are
  refused; other nodes are unaffected.
* **Faults don't close it.** It may open under ALARM, so a new fault mid-way
  doesn't end it either.
* **Closes** after `RUN`, on an abort, on an estop, or when the host is silent
  past a timeout.
* **On close, whatever the cause,** the target's exclusion returns to what it
  was on open. A node included on open (down counts as included) is included
  again through branch 4a's include path, which restarts it and voids its
  datum; one excluded on open stays excluded. A node left mid-update comes
  back down with `no_image`, and the host opens the context again to retry.

**The pipeline, stage by stage.** Write runs left to right, read right to
left.

```text
host ──USB──► Core 0 ──RPC + page buffer──► Core 1 ──RS485──► node bootloader
```

| Stage | Unit | Limit | Check |
| --- | --- | --- | --- |
| Host | 512-byte page as a record: magic, seq, address, data, CRC8 | none | builds the record CRC8 |
| USB CDC | a byte stream; the 64-byte packets and TinyUSB's 256-byte buffers are invisible to the code | ~1 MB/s, flow-controlled, lossless | USB's own per-packet CRC and resend |
| Core 0 | a whole record, in a new receiver (the packet buffer `pktBuf` holds 62) | two pages held | the record CRC8 (framing) |
| Core 0 → Core 1 | one page op over the shared page buffer | one in flight | |
| Core 1 → bus | frames of ≤ 259 bytes ([id][cmd][len ≤ 255][payload][crc]); a page is 240 + 240 + 32 | ~3 ms per 240-byte chunk at 921.6 kbaud | bus CRC8 per frame |
| Node bootloader | 259-byte frame buffer, one 512-byte page buffer; chunks in order from offset 0 | the last chunk's ack follows the erase and write, ~15 ms | its folded CRC-32 at `COMMIT` |

* **The bottleneck is the node's flash:** ~21 ms per page (~6 ms on the bus,
  ~15 ms writing), against ~0.5 ms per page on USB.
* **Read:** the node replies ≤ 251 bytes per chunk; Core 1 fills the page
  buffer; Core 0 writes the whole page as one frame. `Serial.write` of a
  520-byte frame waits under 1 ms for the host to drain the 256-byte
  transmit buffer; nothing is lost.
* **CRCs:** USB, the record CRC8 and the bus CRC8 each guard their own hop;
  end to end, `COMMIT`'s CRC-32 checks a write and the read's done frame a
  backup. No per-page CRC-32.
* **Core 1's receive buffer** (`receivePacket`, `rxBuf[32]`, no bound on the
  index) grows to `BUS_FRAME_MAX` with a bound. Today a long frame, or noise
  with a large length byte, overwrites Core 1's stack.
* **Timeouts:** `RESPONSE_TIMEOUT_MS` (20 ms) is near a last chunk's ~15 ms
  write plus its time on the bus, so the page ops use the per-request
  timeout too, not only `COMMIT`.

**Files:** `src/rp2350/core0/cmd/table.h`, `core0/data_plane.cpp`,
`src/rp2350/ipc/` (with `shared_state.h` for the context and state),
`core0/ops/` (the context, `bus.cpp`), `core0/cmd/gate.h`,
`core1/rpc_server.cpp`, `core1/bus/`. **Docs:** `reference/packets.md`,
`reference/commands.md`, `system/wire.md`, `system/controller.md`,
`system/bus.md`.

**Status:** merged. Unblocks branch 5.

**Outcome:**

* **Deviations:**
  * **Reads use 240-byte chunks** (240 + 240 + 32), as writes do, not the
    node's 251: one constant, `NODEFLASH_CHUNK`.
  * **A failed write chunk isn't retried;** the page is. The node takes a
    page's chunks only in order, so a resent middle chunk is refused. A read
    chunk is retried up to three times.
  * **Opening sends `ENTER_BOOT`** unless the node already answers
    `NODE_TYPE_BOOT`; an unreachable node leaves the context closed and the
    masks as they were.
  * **Under an e-stop the close is quiet:** a target included on open is
    marked down `reset`, not included, so no `RUN` goes out mid-sweep.
  * **`bus_include` and `bus_exclude` are refused inside for every node,**
    not only the target: they are `K_CLEAR`, refused in any context.
  * **A new command kind, `K_NODEFLASH` (7):** every flag bit was taken.
  * **Core 1 checks `estopRequested` between chunks,** so the sweep waits
    at most one chunk, not a page.
  * **`receivePacket()` takes the caller's buffer size:** besides its own
    buffer, it copied any payload into callers' 32-byte buffers.
  * **`crc8()` takes a `uint16_t` length:** a 520-byte record's CRC was
    taken over 8 bytes. The same for every length up to 255.
  * **`scripts/nodeflash.py`** (`info`, `read`, `write`) is the bench tool
    until the host has its own.
* **For branch 5:**
  * The records, replies and commands are in `reference/packets.md` and
    `reference/commands.md`; `web/src/packets/constants.ts` lacks them, so
    the "byte for byte" claim in `packets.md` is untrue until branch 5 adds
    them. State 10 and context 4 are new to the host's status decode.
  * **`wire.md` wasn't touched:** its stamp is `0d5cf2b`, behind ~2,900
    lines of unrelated host link drift. Branch 5 re-checks it and adds the
    node-flash traffic.
  * The host keeps at most two pages unacked, sends `SEQRESET` before the
    first page and not mid-transfer (the seq counts queued pages), and
    resends from the oldest unacked page on `NACK_NODE`. The commit CRC is
    CRC32 over id ‖ `APP_START` (u32 LE) ‖ image; `scripts/nodeflash.py`
    computes it.
  * Flashing an axis node unmaps its axis: open excludes it, and the
    re-include doesn't map. `unalarm` or `axes_map` maps it again.
* **Bench** (Pico on COM8; node 6 written, nodes 3 and 6 read):
  * Read 11 pages in 0.11 s (~48 KB/s); written ~36 ms per page (plan:
    ~21), 128 KB in about 9 s. Every check matched: frame CRC8s, the range's
    CRC32, the node's folded CRC.
  * Refusals: records outside the context, an absent node, the gate inside
    (`jog`, `home`, `nodestat`, `bus_include`/`bus_exclude`, a second
    `nodeflash`, `axes_enable`, `unalarm`), unaligned or empty ranges, a
    read past flash, a third page (`FULL`), a command mid-transfer
    (`busy`), a duplicate seq.
  * Failures: a bad commit CRC; a page into the trailer (`NACK_NODE ...
    nak bad_arg`); host silence, `ABORT` and `stop` with a page on the bus;
    node 3 left without an image (`no_image`, F_BUS, ALARM) and rewritten
    from ALARM; bus power cut mid-write (`NACK_NODE ... timeout`, context
    kept open, resumed from the unacked seq once powered).
* **Out of scope:**
  * **`F_UNMAPPED` after the first `stop` following a boot:** the estop
    fences the default map's X and Y slots while their request stands, and
    a fenced slot satisfies only `-`. Existing behaviour; `unstop` forgets
    the request.
  * **A bus power cut restarts every node;** each is found down `reset` at
    its next relay, and `bus_include` brings it back.

### Branch 5: `feature/nodeflash`

**Type:** feature. **Depends on:** branch 4b.

**Purpose:** flashing node applications over the bus from PlatformIO, through
`scripts/nodeflash.py`, with no host involved. `nodeN` stays UPDI only.

* **`env:nodeflash`** builds nothing of its own. Its script adds custom
  targets, shown under Project Tasks → nodeflash → Custom:
  * **Flash all** (1–8) and **Flash node 1** … **Flash node 8**;
  * **Flash selection**, for the ids in `custom_nodes` (`3`, `1-3,6`).
  Each builds the selected `nodeN` envs, then writes them one node at a time
  with `nodeflash.py write`, stopping at the first failure. A plain `upload`
  fails with a pointer to the targets.
* **`custom_backup`** (`yes`/`no`): before writing a node, `nodeflash.py read`
  saves its image to `.pio/nodeflash-backup/node<id>-<timestamp>.bin`.
* **Ranges from the editor:** `.vscode/tasks.json` runs Flash selection with
  `-O "custom_nodes=…"` (and `custom_backup`) from VS Code input boxes, via
  Terminal → Run Task. The sidebar can't take arguments.
* **Identity check:** before writing, the node's `id` and `type` from
  `nodeflash_info` must match the env's `custom_node_id` and `-DNODE_TYPE`.
  No metadata goes in the image: the application has no version, and a
  wrong-id image already fails the folded CRC at `RUN`.

**Files:** `platformio.ini` (`env:nodeflash`), `scripts/pio/nodeflash.py`
(new), `scripts/nodeflash.py`, `.vscode/tasks.json` (new). **Docs:** `system/firmware-build.md`;
`reference/packets.md` says the node-flash records live in the firmware and
`nodeflash.py` only, not the host; a new `system/node-update.md`: the update
end to end, as `system/jobs.md` does for a job. Start it from branch 4b's
pipeline (diagram, stage table, bottleneck, which CRC covers what) and add
the script's loop; the layer pages keep their details and the new page links
them.

**Status:** merged. The plan's last branch.

**Outcome:**

* **Deviations:**
  * **No image metadata:** the script checks the bootloader's id and type
    against the env's `custom_node_id` and `NODE_TYPE`. The application has
    no version to carry.
  * **`NODEFLASH_NODES` and `NODEFLASH_BACKUP`** override `custom_nodes` and
    `custom_backup`: `pio run` has no `-O` to set a project option.
    `.vscode/tasks.json` sets them from its input boxes.
  * **A pre-script, not a post-script:** with a post-script, the env's Build
    failed with "Nothing to build" before the script ran. Build now prints
    how to use the targets and succeeds; Upload refuses.
  * **A typed prompt was tried and dropped:** a sidebar task does pass
    keyboard input to the script, but the terminal shows the prompt only
    after Enter, even flushed.
  * **`nodeflash.py write`** gained `--type`, `--backup` and `.hex` input;
    `main` is split into `read()` and `write()`. A failed page isn't resumed:
    a rerun writes the whole image.
  * **The port** is found by the Pico's USB vendor id when none is set.
* **Bench** (Pico on COM8):
  * Flash node 6 with a backup: the backup read checked, 5264 bytes written
    at ~35 ms per page, committed and read back; the backup then written
    back from its `.bin`.
  * `--type VACUUM` on node 6 refused before invalidating.
  * "Nodeflash: selection" from the editor task wrote nodes 1, 2, 3, 4 and 6
    in ~40 s, builds included.
  * `6,5`: node 6 written, node 5 (not on the bus) failed at open, the run
    stopped with "Written: 6".
  * `1,6` with a backup: two checked images with one timestamp, then both
    written.
* **Out of scope:**
  * **`wire.md`'s drift:** its stamp is `0d5cf2b`, behind ~3,050 lines,
    mostly `web/src/link/`. Branch 5's docs left the node-flash traffic out
    of every page, for `wire.md` to take when re-checked; it did, in
    `refactor/system-wire-check`, which also moved the sender's page rules
    there from `packets.md`.
  * **Host-side update:** deferred (Open questions).

## Open questions

* **Watchdog:** the node application has none. Its own change: a timeout, a
  feed point in `loop()`, and what a reset mid-move means. A watchdog reset
  lands in the bootloader like any other.
* **Image metadata:** not needed while nodes are flashed from their envs
  (branch 5). An application version, if one is wanted, is its own change.
* **Host-side update (deferred):** a TS port of `nodeflash.py` in `urumi-host`
  and an Upload button in the UI, only if nodes must be flashed without
  PlatformIO. It would add the records to `web/src/packets/`, and the Python
  and TS tests would share test vectors (a page record, a folded CRC).
* **Bench check (deferred):** that the NVM controller refuses self-programming writes to
  BOOTCODE, from the bootloader itself. The identity's "UPDI only" rests on it.
* **Out of this plan:** `BUS_ADDR_MAX` set from `env:pico`'s build flags
  (today a literal in `shared_state.h`, `config_decode.h` and
  `web/src/transport/sim.ts`); `hall_capture` may be due for deletion.
