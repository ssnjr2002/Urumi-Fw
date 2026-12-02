# Machine fixes

**Closed.** Branches 1–6 are merged.

Small fixes and improvements found running the machine, one section per
branch.

## E-stop and selection: never stuck at none

After `stop` and `unstop` the axes map is forgotten, so the selection reads
`none` while the laser stays on. A job then fails `NOT_HOMED x` although
every node homed, because the X homed bit lives on the slot, not the node;
`select anchor` maps X and Y back and the same job runs. A Z jog with the
anchor selected is refused `NO_CONFIG`, which names the wrong cause.

### Vocabulary

| Word | Means |
| --- | --- |
| selection | the controlled point: a head, the anchor, or none (`framesSelected`) |
| anchor | the laser dot; selecting it maps X and Y and turns the laser on |
| `axesSelectAnchor` | the one path that selects the anchor, beside `axesSelectHead` |
| `AXIS_UNAVAILABLE` | new NACK `0x18`: an axis the request needs can't be put under control |

### Decisions

* The laser shows the anchor is selected. Whatever selects the anchor
  turns it on. Make-safe turns it off on the laser's node, so the e-stop
  sweep, `unstop` and `makesafe` all leave it off.
* `unstop` ends by selecting the anchor, without `framesReset`, so the
  work zero survives: the anchor with a laser,
  `defaultHead` without. A node that won't map leaves ALARM `F_UNMAPPED`, as
  at boot.
* A job selects for itself and never needs a selection beforehand:
  placement through `axesSelectAnchor` (fails `no_pointer`), each layer
  through `axesSelectHead`.
* Homing is checked by node (`originValid`), independent of the selection.
* `TOOL_UNAVAILABLE` stays for what config or bus rules out (no head, no A,
  power or laser node down or excluded). `AXIS_UNAVAILABLE` is for an axis
  that can't be controlled now: a head that won't select, a jog on an axis
  with no mapped node (X and Y included).

## Branch 1: `fix/estop-selection`

### Plan

* **Type:** fix. **Depends on:** nothing.
* **Commits, in order:**
  1. `refactor`: `axesSelectAnchor(const char** why)` in `ops/axes_map`, from
     `select anchor` ([cmd/frames.cpp:59-78](../../src/rp2350/core0/controller/cmd/frames.cpp)).
     Used by `cmdSelect`, placement's `selectPointer`
     ([seq/place.cpp:96](../../src/rp2350/core0/controller/seq/place.cpp)) and
     `controllerApplyDefaultMap`
     ([seq/controller.cpp:11](../../src/rp2350/core0/controller/seq/controller.cpp)),
     which keeps its `framesReset` first.
  2. `fix(node)`: `node_make_safe` turns the laser off on a `NODE_HAS_LASER`
     node ([dispatch.cpp:50](../../src/node/dispatch.cpp)). The sweep already
     make-safes every node; its `board_safe_pins` sets only the stepper pins.
  3. `fix`: `cmdUnstop` ends with `axesSelectAnchor`
     ([cmd/lifecycle.cpp](../../src/rp2350/core0/cmd/lifecycle.cpp)).
  4. `fix`: `JOB_HDR` checks X and Y homed with `originValid` on their nodes,
     as Z already is ([data_plane.cpp:259-268](../../src/rp2350/core0/data_plane.cpp)).
  5. `feat(wire)`: `AXIS_UNAVAILABLE` 0x18. `LAYER_HDR`'s failed head select
     ([data_plane.cpp:448-451](../../src/rp2350/core0/data_plane.cpp)) sends
     `head N not selected: <why>`; CJOG on an axis the selection lacks
     ([ops/cjog.cpp:66-67](../../src/rp2350/core0/ops/cjog.cpp)), checked by
     its mapped node since `framesAxis` returns X and Y unmapped, sends
     `axis not available for the selection`. Host: `web/src/packets/nack.ts`.
* **Files:** `src/node/dispatch.cpp`, `src/rp2350/core0/ops/axes_map.*`, `ops/frames.*`,
  `controller/cmd/frames.cpp`, `controller/seq/place.cpp`,
  `controller/seq/controller.cpp`, `cmd/lifecycle.cpp`, `data_plane.cpp`,
  `ops/cjog.cpp`, `usb_protocol.h`, `web/src/packets/nack.ts`.
* **Doc pages:** `reference/packets.md`, `reference/host-api/packets.md`,
  `reference/commands.md` (`stop`, `unstop`, `select`; `slot_map` sits
  below the selection: it changes no selection or laser, so after
  `slot_map - - - -` the status can still read `anchor` while jogs are
  refused `AXIS_UNAVAILABLE`), `system/jobs.md`,
  `system/controller.md`, `system/wire.md`.
* **Settled:** the host ends a job on `AXIS_UNAVAILABLE` with no change, as on
  any code it doesn't resend or hold on (`link/session.ts`).
* **Checks:** `pio run -e pico`, `pio run -e node3`; `pnpm typecheck`, `pnpm lint`, `pnpm test`
  in `web/`. On the machine, node 3 flashed over the bus: `stop` turns the
  laser off, `unstop` shows the anchor with the
  laser on, a job starts without a `select`.

### Status

merged

### Outcome

* **Deviations:** `axesSelectAnchor` takes `keepWrongType` as well, so boot
  and `unstop` keep a wrong-type node pending as before. `unstop` ends with
  `controllerSelectDefault()`, split from `controllerApplyDefaultMap()`
  without its `framesReset`: the anchor with a laser, `defaultHead` without.
  Placement maps X and Y itself now, through `axesSelectAnchor`.
* **Added on the machine:** `get laser` read `on` after `stop` with the dot
  off; the cached state now goes `off` on a laser node's make-safe and on
  the e-stop sweep (`rpcLaserSwept`).
* **Unblocks:** nothing waits on this branch.
* **Out of scope:**
  * `slot_map` bypasses the selection; documented in `reference/commands.md`,
    not changed.
  * A `JOG_NACK` carries no text, so a refused jog can't say which axis.
  * The host's `Nack` lacks `NODE` 0x17.
  * `system/jobs.md` keeps its stamp at `821fac6`: about 1,200 lines of
    drift from earlier commits were not checked. Re-check the whole page.
  * In a worktree with `web/node_modules` linked to `main`'s, pnpm's deps
    check tries to reinstall; run scripts with
    `--config.verify-deps-before-run=false`.

## Branch 2: `fix/place-toolchange`

Seen on the machine: after a job, `wclear`, then the same job again,
placement started the dot at 125.919, 121.919 instead of the boot start
54.612, 5.000. The job's first layer wanted tool 2, still mounted on head 0
but unzeroed by the `wclear`, and the tool change unmounted it and drove to
the mount position.

### Plan

* **Type:** fix. **Depends on:** nothing.
* **Causes:**
  * Placement starts the dot at the work zero plus `lastOff`, the last set
    job's (xmin, ymin)
    ([seq/place.cpp:23,112-113,173-174](../../src/rp2350/core0/controller/seq/place.cpp)).
    `wclear` resets the work XY to the boot corner
    ([ops/frames.cpp:26-35](../../src/rp2350/core0/ops/frames.cpp)) but
    leaves `lastOff`, so it pairs the old offset with the new zero.
  * The tool change has two paths: ready (mounted and zeroed) or the full
    stop ([seq/toolchange.cpp:32-34,77-101](../../src/rp2350/core0/controller/seq/toolchange.cpp)).
    A mounted, unzeroed tool takes the full stop: `toolsMount(head, 0)`,
    park the Zs, A to machine 0, a line to the mount position.
* **Commits:**
  1. `fix(pico)`: `lastOff` goes back to zero wherever the work XY is reset
     (`framesResetWorkXY`: `wclear`, `framesReset`), so placement after
     `wclear` starts where it does after boot.
  2. `fix(pico)`: the tool change with the wanted tool already mounted on
     the head but unzeroed: select the head, park the Zs, then TOOL_WAIT.
     No unmount, no A turn, no line to the mount position. The resent
     header's check is unchanged.
* **Files:** `controller/seq/place.*`, `ops/frames.cpp`,
  `controller/seq/toolchange.*`, `data_plane.cpp` and `usb_protocol.h`
  (comments).
* **Doc pages:** `system/jobs.md` (placement's start, the tool change),
  `reference/commands.md` if `wclear`'s entry names placement.
* **Checks:** `pio run -e pico`. On the machine: the log above repeated;
  the second placement starts at the boot point, and the change holds
  without unmounting.

### Status

merged

### Outcome

* **Deviations:** the reset reaches placement through a counter,
  `framesWorkXYResets()` in `ops/frames`, since `ops` can't call up into
  `controller/seq/place.cpp`; placement stores it at `place set` and drops
  `lastOff` once it moves. The two fixes landed as one `fix(pico)` commit.
  A zero-only change also skips the full stop's X/Y homed, mount position,
  jog feed and A checks. `machine/positioning.md` needed no change.
* **On the machine:** knife on head 0, `demo.svg`'s knife layer, cut in the
  air: placement after `wclear` started at the boot point 54.612, 5.000;
  the change held in TOOL_WAIT with the knife still on, no move to `mount`,
  A unturned; `jog z -5`, `wzero z`, Resume ran all 5 records.
* **Unblocks:** branch 3, `feature/wclear-axes`.

## Branch 3: `feature/wclear-axes`

### Plan

* **Type:** feature. **Depends on:** branch 2 (both touch the `wclear`
  path).
* **`wclear` by axis,** mirroring `wzero`
  ([cmd/frames.cpp:153-159](../../src/rp2350/core0/controller/cmd/frames.cpp)):

  | Command | Clears |
  | --- | --- |
  | `wclear x`, `wclear y` | that axis, back to the work area's min corner |
  | `wclear z` | the selected head's Z |
  | `wclear` | XY and the selected head's Z |

  Bare `wclear` no longer clears the other heads' Zs.
  `wclear z` is admitted in TOOL_WAIT; XY stays refused in a job.
* **`wzero` refuses an axis already zeroed:** `err zero_already_set <axis>`; `wclear` it
  first. XY gains a set flag beside Z's `zSet`
  ([ops/frames.cpp:17](../../src/rp2350/core0/ops/frames.cpp)), set by
  `wzero`, `wset` and `place set`, cleared by `wclear` and boot.
  `wset` overwrites (the value is typed on purpose); `place set` is the
  job's own XY zero and is not refused.
* **Settled in Write:**
  * The refusal is `err zero_already_set <axis>`, naming the first axis
    already set, as `err not_homed x` does. Bare `wzero` is refused if any
    of its axes is set; nothing is set.
  * No `wclear all`: each head's Z is cleared by selecting it.
  * Host: `Commands.wclear(axes?: readonly ("x" | "y" | "z")[])`, mirroring
    `wzero`; the simulator answers `wclear` and refuses a second `wzero z`.
* **Files:** `controller/cmd/frames.cpp`, `ops/frames.*`,
  `control_plane.cpp` (`wclear`'s gate), `controller/seq/place.cpp`;
  `web/src/link/commands.ts`, `web/src/transport/sim.ts`.
* **Doc pages:** `reference/commands.md` (`wclear`, `wzero`, `wset`,
  `zero_set`), `system/controller.md`, `system/jobs.md` (TOOL_WAIT's
  commands).
* **Checks:** `pio run -e pico`; `web/` checks if touched. On the machine:
  each `wclear` form, `wzero` twice refused, re-zero after `wclear z` in a
  tool change.

### Status

merged

### Outcome

* **Deviations:** the demo gained `wclear x y`, `wclear z` and `wclear`
  buttons beside the `wzero` ones. X and Y reset one at a time through
  `framesResetWorkAxis`; each reset moves `framesWorkXYResets`, so
  placement drops `lastOff` after `wclear x` alone too. `framesWorkSet(k)`
  reports any axis, Z as the Z head's. `controller.md` needed no change.
* **On the machine:** over serial after `home`, with head 0 selected:
  `wzero z` twice refused `err zero_already_set z` (also for `z_switch`),
  `wclear z` then `wzero z` ok; the same for X; `wset x` over a set X ok;
  bare `wzero` refused on a set X; `wclear z` with the anchor
  `err no_head`. `wclear z` in TOOL_WAIT was checked in the simulator only,
  not on the machine.
* **Unblocks:** nothing.

## Branch 4: `fix/layer-z-range`

Seen on the machine: Z zeroed with the tip at the top of its travel, then a
job. The layer was taken, its first record was refused `OUT_OF_RANGE` "mesh
takes z out", the session ended, and the job was left in `BUFFERING` for
Cancel or Abort.

### Plan

* **Type:** fix. **Depends on:** nothing.
* **Causes:**
  * The layer's tool header checks X and Y only
    ([data_plane.cpp:499-510](../../src/rp2350/core0/data_plane.cpp)). Z is
    first checked at a record, on the lift, travel and plunge
    ([planner/queue.cpp:680-690](../../src/rp2350/core0/planner/queue.cpp)).
  * `PQ_SOFT_LIMIT` covers Z on a lift, plunge or travel, the mesh on a
    curve, A's range and a blade's swing past X or Y. `plannerNack()` names
    them all "mesh takes z out"
    ([data_plane.cpp:257](../../src/rp2350/core0/data_plane.cpp)).
* **Decisions:**
  * A layer whose heights don't fit at the head's zero isn't ready, as an
    unzeroed head isn't ([data_plane.cpp:461](../../src/rp2350/core0/data_plane.cpp)).
    The tool header gets `NACK_TOOL_CHANGE`, and the change, finding the
    tool mounted and zeroed, lands straight in `PAUSED`
    ([toolchange.cpp:79](../../src/rp2350/core0/controller/seq/toolchange.cpp)),
    as a ready change already does ([conn-lost.md](conn-lost.md) branch 3).
    `toolchange.cpp` is unchanged and the Zs aren't parked. The operator
    re-zeros in `PAUSED` (`wclear z`, jog, `wzero z`) and resumes; the
    resume header is checked again in `takeLayer()`. Nothing new on the
    wire, and the session's `tool` hold, left from `PAUSED`, covers it.
  * The mesh offsets come from the live mesh (`meshOffsetAt`) at the tip
    positions (work zero plus box): the latch is per ring, and the previous
    layer may still run. Their extremes over the box are exact: the box's
    corners, the grid nodes inside it, and its edges' grid-line crossings.
  * Checked: the travel height (`clearZ()`) and cut height (`cutZ()`)
    ([queue.cpp:483-484](../../src/rp2350/core0/planner/queue.cpp)), each
    with the mesh's lowest and highest offset over the layer's box, against
    Z's soft range. The records are still checked as today.
  * The tool header's box is kept with the layer, so a layer resumed by its
    header alone (`PAUSED`, `TOOL_WAIT`) is checked too.
  * Refusal texts say what failed, by how much, and what to do, within
    `NACK_TEXT_MAX` (48). `NACK_TOOL_CHANGE`:

    | Cause | Text |
    | --- | --- |
    | tool not mounted | `tool 2 not on head 0, mount it` |
    | Z not zeroed | `head 0 z not zeroed, wzero z` |
    | another head, bus busy | `head 1 waits for the bus to rest` |
    | travel too high | `z travel 3.20 mm over max, zero lower` |
    | cut too low | `z cut 1.50 mm under min, zero higher` |

    `NACK_OUT_OF_RANGE` on a record, naming its move:

    | Move | Text |
    | --- | --- |
    | lift | `z lift 3.20 mm over max` |
    | plunge | `z plunge 1.50 mm under min` |
    | mesh walk on a curve | `z mesh 0.80 mm over max` |
    | A's cable range | `a axis past cable limit 360.0` |
    | a blade's A turn | `a axis turn takes blade tip past x` |
  * The host: `Session.holdText`, the text of the refusal that started the
    hold, set and cleared with `hold`. The demo's job line shows it.
* **Files:** `data_plane.cpp`, `planner/queue.*`, `ops/mesh.*`;
  `web/src/link/session.ts`, `web/src/transport/sim.ts`, `web/demo/index.js`,
  `web/test/wire/link/job-session.test.ts`.
* **Doc pages:** `system/jobs.md` (§1 range checks after preflight, §3 tool
  change, §4 checks on the curves, §7), `reference/host-api/session.md`.
* **Checks:** `pio run -e pico`; `web/` checks. On the machine: Z zeroed at
  the top, a one-layer job holds in `PAUSED` at the layer, `wclear z`,
  `wzero z` lower, Resume runs it.

### Status

merged

### Outcome

* **Deviations:** the A cable refusal is `a axis past cable limit 360.0`,
  with no A value: it fires when no equivalent of the heading fits, so
  there is no single A to name. The planner library gained
  `meshRange()`, with a native test; `plannerLayerHeights()` gives the
  heights to the planner and the layer check alike. The refusal text for
  a record is set by `queue.cpp` (`plannerSoftLimitWhy()`); jogs and
  sequences keep their own. `reference/packets.md` was also updated, its
  stamp moved from `4bd53c1` after reading the whole drift.
* **The sim** says why a tool change holds, as the controller does, but
  doesn't model Z's range: the `z travel`/`z cut` holds show only on the
  machine.
* **Out of scope:** other A refusals keep their texts. A record for a
  tangential or chamber tool with A not homed is refused `BAD_STATE`
  `planner` (`queue.cpp`), which tells the operator nothing; it deserves
  `a axis not homed`. `no_limits` for A and `head N no_a` are config
  refusals, left as they are.
* **Checks:** `pio run -e pico` clean; native 208/208; web typecheck and
  lint clean, 681 passed, 1 skipped. The demo was not run in a browser.
* **Bench deferred:** not flashed. Z zeroed at the top, a one-layer job
  holds in `PAUSED` at the layer with `z travel … over max, zero lower`;
  `wclear z`, `wzero z` lower, Resume runs it.
* **Unblocks:** nothing; the plan is closed.

## Bench findings

The deferred bench checks of this plan, [conn-lost.md](conn-lost.md) and the
refusal-text change, run on `main` at `9fe8190`. Issues are collected here
and fixed later.

### Checks run

| Check | Result |
| --- | --- |
| `JOB_HDR`, nothing homed | `NOT_HOMED` `x not homed, home x` |
| `JOB_HDR` while homing | `BAD_STATE` `HOMING` |
| second `JOB_HDR` in a job | `BAD_STATE` `JOB`, job kept |
| port closed in `PREFLIGHT` | job ended, IDLE |
| Z zeroed at the top, pen layer | held `PAUSED`, `z travel 2.00 mm over max, zero lower, then Resume`, shown on the demo's job line |
| port closed mid-cut | `PAUSED`, flag `hostLost`, Z lifted; `wzero z` `err host_lost` |
| reloaded demo takes over mid-cut job | reattached, `held: paused`; Resume ran to the end |
| port closed in `PLACE` during the placement route | the route finished, `PLACE` kept, flag set; `place set` `err host_lost` |
| reloaded demo takes over in `PLACE` | `held: place`; `place set`, Execute ran all 5 records |
| Z unzeroed, job | held `TOOL_WAIT`, `head 0 z not zeroed, wzero z, then Resume`; Z parked at the top |
| port closed in `TOOL_WAIT` | flag set; `wzero z` `err host_lost`; `LAYER_HDR` `CONN_LOST` `port closed, reattach with JOB_HDR` |
| reloaded demo takes over in `TOOL_WAIT` | `held: tool`; `wclear z` ok, `wzero z` ok, a second `wzero z` `err zero_already_set z` |
| wrong job takes over in `PLACE` (square moved) | `JOB_MISMATCH b882cd02`; job kept `PLACE`, flag still set, id `4937898b` |
| silence over 5 s in `RUNNING` (demo Disconnect, bridge holds DTR) | `PAUSED`, flag `hostLost`; `get host` 0, then 1 after the reattach |
| silence over 5 s in `PLACE` | no change, flag clear, `get host` 1 |
| tool change for a new layer, same session (pen then knife) | `TOOL_WAIT`, `tool 1 not on head 0, mount it`, pen unmounted; swap, `mount 0 1`, `jog z -5`, `wzero z`, Resume ran layer 1 |
| tool change from a pause, taken over (knife) | Pause mid-cut, `wclear z`, Resume: `TOOL_WAIT` `head 0 z not zeroed`; port closed, reattached `held: tool`; `jog z -5`, `wzero z`, Resume ran the layer from record 0 |
| knife layer, `p` 2, `t` 1 | `BAD_FIELD` `plunge 1.00 mm into bed, max overcut 0.00`; job left `BUFFERING` for Cancel |
| knife layer, `p` 0 | refused by the host before sending: `tool knife plunges, so needs a depth above 0`; the controller's `plunge depth must be over 0` not reached |
| after `reset`, `home only 1 2`, `JOB_HDR` | `NOT_HOMED` `head 0 z not homed, home z` |
| X, Y, Z homed, A not, knife job | preflight `TOOL_HDR` `NOT_HOMED` `head 0 a not homed, home a`, job ended IDLE. The `BEZIER` text `a axis not homed, home a` is behind this check and wasn't reached |
| re-zero in `TOOL_WAIT` after takeover | `wclear z`, `jog z -5`, `wzero z`, Resume accepted, ran all 5 records |

### Issues

1. **No way to re-zero Z in `PAUSED`.** Branch 4's recovery (`wclear z`, a
   jog, `wzero z` in `PAUSED`, [system/jobs.md](../system/jobs.md) §3)
   can't be done: `jog` runs in `step`, `tool wait` and `place` only, and
   answers `err bad_state` in `PAUSED`. `wclear z` there answered `ok`.
   **Decided:** admit `jog` in `PAUSED` (option B), rather than landing the
   hold in `TOOL_WAIT`.
2. **A reloaded demo can't take over its own job.** Pen job at 5 mm/s,
   bridge stopped about 6 s into the first record: the job landed `PAUSED`,
   flag `hostLost`, Z lifted to 2.000, resume point 0/0, `wzero z` refused
   `err host_lost` (all as designed). After a reload with the same SVG,
   feed and head, Start session sent a `JOB_HDR` with id `4937898b`; the
   controller held `4dff1af5` and answered `JOB_MISMATCH`. The id is a CRC
   of the frames (`jobIdOf`, `web/src/link/session.ts:77`), so something in
   the frames differs between the two sessions. Cause not yet found.
   **Cause: the bench script, not the host.** The feed field, set by script
   right after loading the SVG, sometimes didn't reach the layer (its line
   read `feed: default`), so the two sessions sent different feeds. Seen
   again on the knife takeover: `JOB_MISMATCH` until the layer read
   `feed: 5`, then the reattach was taken. No change needed.
3. **A session doesn't end its job.** After the last record the job waits
   in `BUFFERING` until someone sends `cancel`; by design, taken over or
   not. **To consider:** the session sends `cancel` itself once every
   record is sent and the queue has run dry. Seen alongside, twice: the
   manual Cancel's summary read one ACK short (`sent 5 acked 4`,
   `sent 8 acked 7`), so the last record's ACK seems never to reach the
   session; an automatic `cancel` waiting on it would never fire.
4. **A taken-over tool hold loses its reason.** The session that was refused
   showed `head 0 z not zeroed, wzero z`; the reloaded one that took over
   showed the generic `mount and zero, then Resume`: `holdText` comes from
   the refused `TOOL_HDR`'s NACK, which the new session never saw.
5. **The bridge can fail on a quick reopen.** Restarted 2 s after it was
   stopped, `com_bridge.py` printed `bridge up`, then its reader thread died
   on `ReadFile failed (PermissionError 22)`, and the page got no
   `CFG_DATA`. A second restart worked. Bench tooling only.

## Branch 5: `fix/bench-findings`

Issues 1, 4 and 5, and the ACK count of issue 3.

### Plan

* **Type:** fix. **Depends on:** nothing.
* **Vocabulary:** `K_IN_PAUSED` (`0x100`), the admission flag for a paused
  job; `reattachHeld`, the data plane's flag for the first header after a
  reattach; `ready, Resume`, its refusal text when the tool is ready.
* **Jog in `PAUSED` (issue 1):** the kind byte has no free flag bit
  (`K_KIND` takes bits 0–2, the five flags the rest,
  `src/rp2350/core0/ops/machine.h:106`). Widen the kind to `uint16_t` in
  `Cmd` (`cmd/table.h:27`) and `machineAdmit` (`ops/machine.cpp:184`), and
  add `K_IN_PAUSED`, admitted when `jobPaused()`, on the `jog` row
  (`control_plane.cpp:59`) and in `cjogAdmit` (`ops/cjog.cpp:36`). To check:
  Resume after a jog in `PAUSED` goes back to the resume point before it
  cuts.
* **ACK count (issue 3):** `_reattach()` (`web/src/link/session.ts:593`)
  adds the `JOB_HDR` to `_sent` but not its ACK to `_acked`, so a taken-over
  or reattached session reads one short (`sent 5 acked 4`). The firmware
  ACKs every accepted record; none is lost. Count it, with a test.
* **Hold reason on takeover (issue 4):** a session that takes over a tool
  hold resends the held layer's `LAYER_HDR` and shows the refusal's text.
  Found in Read: a resent header is safe only while the tool isn't ready.
  A Z-range hold lands in `PAUSED` (`start()` finds the tool ready,
  `toolchange.cpp:83`), where the host can't tell it from a pause, and a
  header there resumes the job; so does one in `TOOL_WAIT` once the tool is
  mounted and zeroed. **Decided:**
  * A Z-range failure (`layerZFits`) clears the head's work Z, then holds:
    the change parks Z and waits in `TOOL_WAIT`, mounted and not zeroed. The
    hold's NACK keeps the Z text; recovery is a jog and `wzero z`. `PAUSED`
    is then only a pause; a zero cleared there (`wclear z`) is refused at
    Resume and goes back to `TOOL_WAIT`, as a not-zeroed tool.
  * `TOOL_WAIT` is unchanged: it holds a ready tool too, and leaves only on
    a layer header.
  * The first layer header in `TOOL_WAIT` after a reattach never leaves the
    hold: it is refused `TOOL_CHANGE` with `notReady()`'s text, or
    `ready, Resume` when the tool is mounted and zeroed. A flag, set by
    `reattach()` when the job is in `TOOL_CHANGE` or `TOOL_WAIT`, cleared
    by that header or when the job leaves the tool hold any other way. A
    reattach into `PAUSED` doesn't set it, so the operator's first Resume
    there is taken.
  * The host, attaching into `TOOL_WAIT` (`_attach()`, `session.ts:577`),
    resends the layer header and takes the NACK's text as the hold's; in
    `TOOL_CHANGE` it waits for `TOOL_WAIT` first. In `PAUSED` it sends
    nothing. A `wzero z` landing before the resend only turns its answer
    into `ready, Resume`.
* **Bridge reopen (issue 5):** `web/demo/bridge/com_bridge.py` retries the
  open and the first read for a short while, the error printed.
* **Docs:** [reference/commands.md](../reference/commands.md) (where `jog`
  runs), [system/jobs.md](../system/jobs.md) §3 and its transition table
  (the Z-range hold; the first header after a reattach),
  [reference/packets.md](../reference/packets.md) (the `TOOL_CHANGE`
  NACK's `ready, Resume`),
  [reference/host-api/session.md](../reference/host-api/session.md) if
  `holdText`'s description changes.
* **Bench:** the re-zero in `PAUSED`; a takeover in `TOOL_WAIT` shows the
  reason; a taken-over job's summary reads `sent N acked N`.

### Status

merged

### Outcome

* **Deviations:**
  * The jog in `PAUSED` also needed the planner's `admit()` (`queue.cpp`)
    to let a jog join a paused job, and `stepLive()` to count a jog on a
    paused ring as moving (`ringOwner != RING_JOB`). Without these the jog
    was refused `bad_state`, or ran unseen by `busy`.
  * `reattachHeld` is cleared by a `JOB_HDR` and by the header it refuses,
    not on every other way out of the hold. A reattach in `TOOL_CHANGE`
    whose tool is ready lands in `PAUSED` with the flag still set; a later
    change in the same job then refuses its first `TOOL_WAIT` header once,
    with the usual text. Harmless, left.
  * The bridge retries without a limit, every second, from the reader
    thread (`port lost`, `port back`); writes while it is down are dropped.
* **Interfaces:** `holdText` is set on a `tool` takeover. `stats()` counts
  the reattach header's ACK and the asking header's NACK. The sim refuses
  the first `TOOL_WAIT` header after a reattach, as the controller does.
* **Findings:**
  * After a `TOOL_CHANGE` NACK, `sent` runs ahead of `acked + nacks` (the
    Z-range run read `sent 13 acked 8 nacks 1`): the frames in flight
    behind the NACK are dropped and resent after Resume, and `sent`
    counts resends. Not a bug.
  * In `TOOL_WAIT` only a closed port closes the session: a page reloaded
    behind a bridge that keeps DTR is still the job's session, and a new
    one stops with `job-held`. Restarting the bridge closes it.
  * A resume after a jog in `PAUSED` cut from about 1.5 mm before where it
    stopped, inside the designed 2 mm overlap.
  * `reset` soft-reboots without dropping USB, so it doesn't exercise the
    bridge's reopen.
* **Checks:** `pio run -e pico` clean. Web typecheck and lint clean;
  683 passed, 1 skipped.
* **Bench** (pen on head 0, in the air):
  * `jog y 10` in `PAUSED`: `ok 1`, `JOGGING`, back to `PAUSED`; Resume
    travelled back lifted and finished, `sent 12 acked 12`.
  * Z zeroed too low for the travel: held `TOOL_WAIT`,
    `z travel 2.50 mm over max, zero lower, then Resume`, work Z cleared;
    `jog z -5`, `wzero z`, Resume ran it.
  * Takeover in `TOOL_WAIT` (Z unzeroed, bridge restarted): `holdText`
    `head 0 z not zeroed, wzero z, then Resume`, `sent 2 acked 1 nacks 1`;
    `jog z -5`, `wzero z`, Resume finished at `sent 5 acked 4 nacks 1`.
  * USB unplugged under 5 s, then 30 s: `port lost`, `port back`, the page
    kept its link. Not run: a reflash through BOOTSEL, which may bring the
    port back under another COM number.
* **Unblocks:** branch 6.

## Branch 6: `feature/auto-close`

The close of issue 3.

### Plan

* **Type:** feature. **Depends on:** branch 5 (both touch
  `web/src/link/session.ts`, and the close relies on the counts).
* A `Session` option: once `done` (all records ACKed, the controller at
  rest in the job with an empty buffer, `session.ts:342`), the session calls
  `close()`. Its name and default settled in Read.
* **Vocabulary:** `closeWhenDone`, an option of `link.session(job,
  { closeWhenDone })`, off by default; the demo turns it on.
* **Decided in Read:** `done` needs a status sample newer than the last
  ACK. An older one can read at rest with an empty buffer before the last
  record has started, and a `cancel` then would close the job without it.
* **Files:** `web/src/link/session.ts`, its options type, the demo's session
  setup, tests.
* **Docs:** [reference/host-api/session.md](../reference/host-api/session.md),
  [system/jobs.md](../system/jobs.md) where it says the operator ends a job.
* **Bench:** a job closes itself to IDLE after its last record, fresh and
  taken over.

### Status

merged

### Outcome

* **Deviations:**
  * The option is an argument of `Link.session()`, not a `Session`
    property; there was no options type, so it is inline. link.md documents
    it as well as session.md.
  * The `done` fix is its own `fix(web)` commit, with a test that fails
    before it.
* **Interfaces:** `link.session(job, { closeWhenDone })`. `done` reads a
  status newer than the last ACK, so it can lag the last ACK by one status
  poll. The demo's job line reads `done, closing`.
* **Findings:**
  * The session needs no status request of its own: the link's 100 ms poll
    brings a fresh sample within one idle pass.
  * A work Z zeroed at the top leaves no room below it: a work or machine
    Z move refuses `err soft_limit z 0.00` until `wclear z`
    (`machine.maxOvercut`).
* **Checks:** web typecheck and lint clean; 686 passed, 1 skipped.
* **Bench** (20 × 20 mm square, pen on head 0, in the air, 5 mm/s):
  * Fresh: closed itself 0.5 s after the last record, `sent 8 acked 8`,
    IDLE.
  * Taken over (bridge stopped in the first record, page reloaded): held
    `paused`, Resume finished it and it closed itself, `sent 5 acked 5`,
    IDLE at the same end point.
* **Unblocks:** nothing; the plan is closed.
