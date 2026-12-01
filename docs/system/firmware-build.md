# Firmware build

**Checked against `0bb8b6e`.** To see what may have changed since:

```bash
git diff 0bb8b6e -- platformio.ini scripts/pio/ scripts/nodeflash.py .vscode/tasks.json src/rp2350/main.cpp src/rp2350/core1/bus/uart_9bit.pio src/node/board/
```

Commands and code names are written as the [notation](../README.md#notation)
says.

The machine runs two kinds of firmware. The controller is one RP2350 that
plans motion and talks to the host. The nodes are small AVR chips, one per
motor or tool, that the controller drives over the RS485 bus. Both are built
from this one repository, with PlatformIO, from one file: `platformio.ini`.

This page explains how that build is put together, from the chips up. It
assumes you know what an Arduino core, a vendor SDK and PlatformIO are in
general; it says which ones this project uses, what it uses from them, and
why the build file is shaped the way it is.

Two names look alike here and mean different things. **PlatformIO** is the
build tool, and its command is `pio`. **Programmable I/O** is a block of the
RP2350 that runs tiny state-machine programs; the page writes it out in full,
or as PIO only after it has been named in a section. PlatformIO is never
abbreviated.

There are three build targets, each a stack of the same four layers:

| Target | Silicon | Arduino core | SDK and libraries | Our source |
|---|---|---|---|---|
| Nodes | AVR128DB32 | DxCore | TMCStepper, SPI, Servo | `src/node/` |
| Node bootloader | AVR128DB32 | none | avr-libc | `src/node_boot/` |
| Controller | RP2350 (Pico 2) | arduino-pico | Pico SDK, ArduinoJson, LittleFS | `src/rp2350/`, `lib/planner/` |
| Tests | the host PC | none | doctest, ArduinoJson | `test/`, `lib/planner/`, parts of `src/rp2350/` |

The sections below take the stack from the bottom: the silicon, the Arduino
cores, the SDK and libraries, our source, and last PlatformIO, which ties
them together and uploads the result. First, a short history.

## History

The controller has always been an RP2350. The first stepper nodes (May
2026) and the first vacuum board (July) were ATtiny3224 and ATtiny3226
boards; every node since June has been an AVR128DB32, and the DB32 boards
replaced the ATtinys. The ATtiny firmware was removed from the tree and is
kept at the tag `archive/attiny-nodes-2026-11`.

## Silicon and boards

PlatformIO needs to know two things about the hardware under each build: the
chip, and the few facts about the board around it that the firmware can't
find out by itself.

### The node chips

Every node is an AVR128DB32, an AVR from Microchip's newer families.

| Chip | Package | Used by | Bus USART | Console USART |
|---|---|---|---|---|
| AVR128DB32 | 32 pins | steppers, knife, vacuum | `USART2` | `USART1` (`Serial1`) |

The bus USART carries RS485 to the controller. The console USART is a second
serial port, wired on some boards to a USB adapter, that the debug builds use
to talk to a PC directly (see [The console](#the-console)). Which USART is
which is set in the board's `board.h`, not in the build file, but it matters
to the build: a probe or console build has to pick the free one.

### Clocks

Every baud rate on a node is divided down from its CPU clock, so PlatformIO
has to be told the clock the board really runs at, in `board_build.f_cpu`.
The chip can't check this. If the number is wrong, the firmware still builds,
flashes and runs, and every serial line is off by the ratio: a 16 MHz board
built as 24 MHz sends 921 600 baud as 614 400, and the bus silently garbles.

The boards run from a crystal (`board_hardware.oscillator = crystal`). Their
PlatformIO template, `avr128db_base`, assumes 24 MHz; the knife board has a
16 MHz crystal, so its envs override it.

The node bootloader runs from the internal oscillator at 24 MHz on every
board, whatever its crystal, and puts the clock back to its reset state
before it jumps to the application.

When bringing up a new board, check its real clock before trusting the bus.
The `hello_serial` scratch envs exist for this: they print a banner at
115 200 baud, and if it arrives garbled the clock is wrong (see
[Scratch envs](#scratch-envs)).

### Board facts that are flags

A few things about a board can't be detected, so they are build flags. They
describe the hardware; they don't choose it.

* `RS485_USE_XDIR`: the board routes the USART's XDIR pin to the RS485
  transceiver, so the USART switches the bus direction in hardware. Without
  it the firmware toggles the direction pin in software. Every board routes
  it.
* `BOARD_DB32_VACUUM`: the DB32 vacuum board has one debug LED where the
  other DB32 boards have an RGB LED.
* `DRV_MICROSTEPPING`: on some DRV8825 boards the microstep pins are
  strapped in solder, not routed to the chip, so the firmware can't set the
  microstepping; the flag has to say what the solder says. Wrong, it puts
  every distance on that axis out by a factor.
* `LIMIT_ACTIVE_HIGH`: the limit switch reads high when pressed.
* The driver chip, `DM542`, `DRV8825` or `TMC_2660`, which is soldered to
  the board.

### The controller chip

The controller is a Raspberry Pi Pico 2, an RP2350 on a standard board, so
there is nothing board-specific to tell the build except the board name
(`rpipico2`). What the build does configure:

* **Two cores.** Core 0 runs the control plane and the planner; Core 1 runs
  the bus. The Arduino core starts both (see
  [The controller's core](#the-controllers-core)).
* **Programmable I/O.** The bus's 9-bit transmit runs on a PIO state machine,
  whose program the build assembles (see
  [The PIO program](#the-pio-program)).
* **Flash.** Part of the flash is a LittleFS filesystem for the config and
  the bed mesh; the build sets its size and can flash its contents (see
  [The controller env](#the-controller-env)).
* **The FPU.** The RP2350 has a single-precision FPU. The build tells the
  compiler that nothing reads `errno` (`-fno-math-errno`), so `sqrtf` is one
  hardware instruction instead of a software routine that sets `errno`.

## Arduino cores

Each chip family has its own Arduino core: the framework that supplies
`setup()`, `loop()`, `Serial`, pin functions and the startup code.

| Chip | Arduino core | PlatformIO platform |
|---|---|---|
| AVR128DB32 | DxCore | `atmelmegaavr` |
| RP2350 | arduino-pico (Earle Philhower) | maxgerhardt's `platform-raspberrypi` |

### The node cores

The nodes use the Arduino core for the parts that aren't timing-critical:
`setup()` and `loop()`, `pinMode()` and `digitalWrite()` for the outputs,
`millis()` for timeouts, and `Serial`/`Serial1` for the debug console.

The bus doesn't go through the core. The bus USART's registers and its
receive interrupt are written directly, because a stream byte must become a
step within microseconds and the core's serial driver isn't built for 9-bit
frames at that pace. The nodes page covers why.

### The controller's core

arduino-pico comes through maxgerhardt's fork of the Raspberry Pi platform,
which the `pico` env names by URL; `board_build.core = earlephilhower`
selects the core.

The project uses it for:

* **Both cores.** arduino-pico runs `setup()` and `loop()` on Core 0 and,
  when they exist, `setup1()` and `loop1()` on Core 1. Defining them is all
  it takes to start the second core; `src/rp2350/main.cpp` only allocates
  the variables both cores share.
* **USB serial.** `Serial` is the USB link to the host.
  `SERIAL_BUFFER_SIZE=256` sets its buffer size.
* **Time.** `millis()`, `micros()`, `delay()`, and
  `rp2040.getCycleCount()` for the probe and debug-step loops on Core 1.

The follower, which emits the steps of every planned move, reads the cycle
counter straight from the core's DWT register instead (`core1/cycles.h`).
`getCycleCount()` builds its count with the SysTick interrupt, so it stalls
while interrupts are off; the DWT counter is one register load and counts
regardless.
* **LittleFS**, which ships with the core.

## SDK and libraries

### The Pico SDK

arduino-pico is built on the Raspberry Pi Pico SDK, and the SDK's headers are
available to any sketch. The controller calls a few of them directly:

| Header | What for |
|---|---|
| `hardware/sync.h` | spin locks and memory barriers between the cores, such as the planner's lock |
| `hardware/pio.h` | loading and starting the PIO program |
| `hardware/clocks.h` | the system clock, to set the PIO program's baud |
| `hardware/gpio.h` | pin setup for the bus |
| `pico/util/queue.h` | the request queue from Core 0 to Core 1 |
### The PIO program

The bus sends 9-bit frames, which the RP2350's UARTs can't, so the transmit
side is a PIO program: `src/rp2350/core1/bus/uart_9bit.pio`. It shifts out
the nine bits and drives the transceiver's direction pin around them.

A `.pio` file is assembled into a C header by `pioasm`. The platform does
this by itself: before compiling, it finds every `.pio` file under `src/`
and writes the header beside it, `uart_9bit.pio.h`, whenever the header is
missing or older than the `.pio`. The header is committed too, so a build
after editing the `.pio` rewrites a tracked file; commit the two together.
Edit the `.pio`, never the header.

### Libraries

| Library | Where | What for |
|---|---|---|
| TMCStepper | stepper nodes on the DB32 | configuring the TMC2660 driver over SPI |
| SPI | stepper nodes | TMCStepper's transport; ships with the core |
| Servo | vacuum node | the six vacuum gates; ships with the core |
| ArduinoJson 7 | controller, tests | decoding the msgpack config blob and runtime edits |
| LittleFS | controller | storing the config blob and the bed mesh; ships with the core |

The libraries that ship with a core need no entry in `lib_deps`; TMCStepper
and ArduinoJson do.

## Our source

PlatformIO compiles everything under `src/` by default. This project turns
that off in every env (`-<*>`) and names what each target compiles:

* `src/node/`: the node application. A core that every node compiles, one
  directory per node type under `types/`, and one directory per chip under
  `board/`.
* `src/node_boot/`: the node bootloader, bare metal, with no Arduino core.
* `src/rp2350/`: the controller.
* `lib/planner/`: the motion planner. PlatformIO's library finder compiles a
  `lib/` library into any env whose source includes one of its headers
  (`#include <planner/planner.h>`), so the controller and the tests share
  it.
* `src/scratch/`: one-off bench programs, each with its own env.

A node application is the combination of exactly one node type and one
board. The build picks the type by which `types/` directory it compiles, and
the board by an include path (`-I src/node/board/<chip>`), so that
`#include "board.h"` finds that chip's header. The node's ID is not in the
application: it is compiled into the bootloader, which the application reads
it from. The link
refuses anything else: the type's hooks have no default, so a build with no
type fails, and two types define the same hooks and the same receive
interrupt, so a build with two fails. The nodes page covers the hooks and
the interrupts.

## PlatformIO

`platformio.ini` is a set of sections. A section named `[env:<name>]` is an
env: something PlatformIO builds. Any other section is just a named group of
settings that envs can borrow from.

The default env, `none`, builds nothing: its pre-script
(`scripts/pio/no_env.py`) stops the build and asks for an env, so plain
`pio run` fails and every build names its env with `-e`.

### Node envs

The node sections form a chain, each extending the one before:

* **`avr128db_base`**, the MCU template: platform, board, clock, upload
  protocol and the board include path. The scratch envs extend it too.
* **`node_app`**: the sources every node compiles, the console's included.
  It links the application at `0x0C00`, after the 3 KB boot section
  (`board_build.text_section_start`), sets the `BOOTSIZE` and `CODESIZE`
  fuses so a fuse write from any node env keeps the boot section, uploads
  with `-D` so a UPDI upload doesn't erase the bootloader, and registers
  Upload Bootloader (`scripts/pio/upload_bootloader.py`).
* **`app_stepper`, `app_vacuum`, `app_knife`**: each adds its `types/`
  directory and its `NODE_TYPE` flag. The vacuum and knife types also add the
  generic receive interrupt, `rs485/isr_generic.cpp`; the stepper type has
  its own.
* **`node1`–`node8`**: one env per physical board, adding its id and its
  board facts.

The bootloader has its own template, `node_boot_base`: bare metal (no
`framework`), the toolchain package that has the DB's device specs, the
internal oscillator, `BOOTSIZE` 6, and the id and type bytes linked at
`0x0BF0` and `0x0BF1`. Its
post-script (`scripts/pio/node_boot.py`) links without the C startup, which
`main.c` replaces. Two envs extend it: `node_boot`, and `node_boot_dbg` with
its console. They build with no id or type (`BOOT_NODE_ID` and
`BOOT_NODE_TYPE` default to `0xFF`), to
check the bootloader and its size; their Upload refuses, since a bootloader
needs a node's id.

```ini
[env:node7]
extends        = app_vacuum
custom_node_id = 7
build_flags    =
    ${app_vacuum.build_flags}
    -DRS485_USE_XDIR
    -DBOARD_DB32_VACUUM
    -DNODE_HAS_PROBE_REPLY
```

`extends` takes every setting from the section named, but when an env sets a
key its parent also sets, the env's value replaces the parent's; it doesn't
add to it. So each layer that adds to `build_src_filter` or `build_flags`
starts with its parent's value, `${parent.key}`. A node env inherits its
sources whole and sets only `build_flags`, and the knife node also its clock.

`custom_node_id` is the node's id. Upload Bootloader compiles it into the
bootloader, with the env's `NODE_TYPE`; `node_console.py --env` reads it too.

### Flags

The flags an env sets fall into four groups.

* **Identity:** `NODE_TYPE` (from the type section), which Upload Bootloader
  also puts in the bootloader. The id is the env's `custom_node_id`, which
  goes into the bootloader, not a flag.
* **Board facts:** `RS485_USE_XDIR`, `BOARD_DB32_VACUUM`, the driver chip,
  `DRV_MICROSTEPPING`, `LIMIT_ACTIVE_HIGH` (see
  [Board facts that are flags](#board-facts-that-are-flags)).
* **What's fitted:** `HAS_LIMIT_SWITCH` and `HAS_HALL_INDEX` (the homing
  sensor; they share a pin, so one or the other), `NODE_HAS_LASER` (only one
  node carries the laser; the others refuse its command), `TMC_CURRENT` and
  `TMC_MICROSTEPPING`.
* **Behaviour:** `NODE_HAS_PROBE_REPLY`, `NODE_IGNORE_FERR`,
  `NODE_HAS_SILENCE_TIMEOUT`, `NODE_DEBUG_CONSOLE`.

What each flag does is listed in `AGENTS.md`.

### The console

`NODE_DEBUG_CONSOLE` in a node env's flags turns on a serial console on the
board's USB-serial USART, so a PC can drive the node through
`scripts/node_console.py` with no controller or bus. There is no separate
debug env: add the flag to the node's env and upload it, remove it and upload
again. `node_app` always compiles `debug_console.cpp`, which is empty without
the flag. The bus works the same either way. The console can't be on with
`NODE_HAS_SILENCE_TIMEOUT`. With the flag, Upload Bootloader puts on
`node_boot_dbg`, so the bootloader answers on the console too.

### The controller env

`[env:pico]` sets everything itself.

* **Platform and core:** maxgerhardt's platform by URL, `board = rpipico2`,
  `board_build.core = earlephilhower`.
* **Sources:** `-<*> +<rp2350/**>`, plus `lib/planner/`.
* **Flags:**
  * `PICO_ALLOW_UNCONFIGURED`, set here, so the bench build has `uncfg`.
  * `ACCEPT_LASER_AS_POWER_TOOL`, commented out.
  * `PLANNER_RAM`, a section attribute that puts the planner's tick path in
    RAM, like the other code that emits steps, so it never waits on flash.
  * `-fno-math-errno` (see [The controller chip](#the-controller-chip)).
  * `SERIAL_BUFFER_SIZE=256`.
* **The filesystem:** `board_build.filesystem_size = 128k`. This takes the
  space from the program region, so the program can never overlap it. It
  holds the config blob, its temporary copy while saving, and the mesh, each
  up to 32 KB.
* **The config image:** `extra_scripts = pre:scripts/pio/config_image.py`,
  with `custom_config_json` and `custom_mesh_json`. See
  [Upload](#upload).

### The test env

`[env:native]` builds for the PC, not a board, and is run with
`pio test -e native`, never `pio run`. It runs the C++ test suites listed in
`test_filter` with doctest.

It compiles with `-msse2 -mfpmath=sse`. The controller's FPU computes in
single precision; the local Windows compiler would otherwise keep
intermediates in 80-bit x87 registers, and results would differ from the
controller's. The tests themselves are covered on the tests page.

### Scratch envs

A scratch env compiles one file from `src/scratch/` and nothing else: no
node core, no bus. Each borrows a template only for its chip, clock and
upload settings.

* `hello_serial1` prints a banner on the console USART, to check a board's
  clock.
* `hall_capture` streams hall sensor samples from the A axis's node, for
  working out its index offline.

Scratch envs stay whole-chip: linked at 0 and uploaded with a chip erase,
which takes the bootloader, the id and the application. Upload Bootloader,
then Upload, puts the node back.

A scratch env inherits its template's clock. Pointed at a board with a
different clock, it needs the same `f_cpu` override as that board's envs.

### Upload

Every env uploads the same way:

```bash
pio run -e <env> -t upload
```

The env decides how: `upload_protocol` (`serialupdi` for the nodes,
`picotool` for the controller) and `upload_port`. Every uploadable env
carries its `upload_port` commented out, so PlatformIO finds the port itself;
uncomment it and set the port, or pass `--upload-port`, to pick one.

A node needs its bootloader first, once per board:

```bash
pio run -e <nodeN> -t upload_bootloader
```

It builds `node_boot` (or `node_boot_dbg`) with the env's `custom_node_id` as
`BOOT_NODE_ID` and its `NODE_TYPE` as `BOOT_NODE_TYPE`, into the env's own
build folder, then over UPDI: a chip
erase, the bootloader, and the env's fuses. The chip erase takes the
application too. Then Upload puts the application on over UPDI with `-D`,
and after it the trailer page (`trailer.hex` in the build folder), as
`CMD_BOOT_COMMIT` would write it, so the bootloader will run the image;
`scripts/node_console.py --env <nodeN> flash` writes both through the
bootloader instead, over the console or the bus. A node runs its application
only after `CMD_BOOT_RUN` ([nodes](nodes.md) §3).

Once a node has its bootloader, its application can also go on over the bus,
through the controller, with no UPDI adapter. The env `nodeflash` does that.
It builds nothing of its own: its Build only prints how to use it, and its
Upload refuses. Its pre-script (`scripts/pio/nodeflash.py`) adds custom
targets instead, under Project Tasks → nodeflash → Custom:

| Target | Title | Writes |
| --- | --- | --- |
| `flash_all` | Flash all | every env with a `custom_node_id` |
| `flash_node<N>` | Flash node N | that env's node, one target per env |
| `flash_selection` | Flash selection | the ids in `custom_nodes`, such as `3` or `1-3,6` |

```bash
pio run -e nodeflash -t flash_node3
```

A target first builds every selected `nodeN` env, so a build error stops it
before anything is written. Then it writes the nodes one at a time with
`scripts/nodeflash.py write`, each env's `firmware.hex` to the node with that
env's `custom_node_id`, and stops at the first node that fails. The script
refuses a node whose bootloader reports another type than the env's
`NODE_TYPE`. [Node update](node-update.md) covers what each write does.

`custom_backup = yes` reads each node's committed image before writing it,
to `.pio/nodeflash-backup/node<id>-<timestamp>.bin`; `nodeflash.py write`
can put such a file back. `pio run` has no option to set a project option,
so the environment variables `NODEFLASH_NODES` and `NODEFLASH_BACKUP`
override `custom_nodes` and `custom_backup`. `.vscode/tasks.json` uses them:
its task "Nodeflash: selection" (Terminal → Run Task) asks for both in input
boxes. The port is `upload_port`, `--upload-port`, or else the one Raspberry
Pi USB device connected.

The controller has a second target for its filesystem:

```bash
pio run -e pico -t uploadfs
```

Before building the filesystem image, the pre-script `config_image.py`
encodes `custom_config_json` into `data/config.bin`, and
`custom_mesh_json`, if set, into `data/mesh.bin`. It does the encoding with
the web package's own encoder (`web/scripts/config-image.ts`,
`mesh-image.ts`), so it needs pnpm on the PATH and `pnpm install` run in
`web/`. In a worktree whose `web/node_modules` links to another checkout's,
pnpm's dependency check offers to reinstall that folder; set
`pnpm_config_verify_deps_before_run=false` for the command. `uploadfs`
replaces the whole filesystem, so it overwrites any
config pushed to the controller since; a plain `upload` leaves the
filesystem alone.

## Glossary

* **env:** a `[env:<name>]` section; something PlatformIO builds.
* **template:** a non-env section an env borrows from with `extends`.
* **interpolation:** `${section.key}`, which pastes another section's value
  in place.
* **`pio`:** PlatformIO's command.
* **PIO:** Programmable I/O, the RP2350's state-machine block.
* **`f_cpu`:** the CPU clock the build assumes.
* **XDIR:** a USART pin that drives the RS485 transceiver's direction.
* **UPDI:** the AVRs' one-wire programming interface; `serialupdi` drives it
  from a USB serial adapter.

## Decisions

* **Interpolation, not chains of `extends`.** A template and a type both add
  sources and flags; `extends` would let only one of them. The alternative,
  a template per chip and type pair, multiplies sections with every type.
* **The board by include path, not by flag.** `-I src/node/board/<chip>`
  makes `board.h` mean that chip's header, with no `#if` chains in the
  source. A flag per chip would put every chip's pins in one header.
* **The node's id in the bootloader, not the application.** The id is
  written once, over UPDI, with the bootloader, which nothing on the bus can
  overwrite; the application only reads it. An image committed for one node
  fails another's CRC check, since the id is folded into it.
* **The config image built by the web's encoder.** The pre-script calls the
  same encoder the host uses to push a config, so the flashed blob and a
  pushed one can't drift. The cost is that `uploadfs` needs the web package
  installed.
* **Node applications over the bus from Python, not the host.** The update
  is a fixed set of records with no schema to share, and
  `scripts/nodeflash.py` already speaks it, so PlatformIO calls that. Going
  through the web host would make every node upload need the web package
  for no check the script lacks.
* **Custom targets, not an upload per node.** `nodeN`'s Upload stays UPDI,
  which works on a node with no bootloader. A sidebar task can't take
  arguments, so the selection is a project option plus an editor task.

## Code

* `platformio.ini`
* `scripts/pio/config_image.py`
* `scripts/pio/upload_bootloader.py`, `node_boot.py`, `nodeflash.py`
* `scripts/nodeflash.py`
* `.vscode/tasks.json`
* `include/boot_layout.h`
* `src/rp2350/main.cpp`
* `src/rp2350/core1/bus/uart_9bit.pio`, `uart_9bit.pio.h`
* `src/node/board/<chip>/board.h`
