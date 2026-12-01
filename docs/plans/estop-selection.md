# E-stop and selection: never stuck at none

**Closed.** Branch 1 is merged.

After `stop` and `unstop` the axes map is forgotten, so the selection reads
`none` while the laser stays on. A job then fails `NOT_HOMED x` although
every node homed, because the X homed bit lives on the slot, not the node;
`select anchor` maps X and Y back and the same job runs. A Z jog with the
anchor selected is refused `NO_CONFIG`, which names the wrong cause.

## Vocabulary

| Word | Means |
| --- | --- |
| selection | the controlled point: a head, the anchor, or none (`framesSelected`) |
| anchor | the laser dot; selecting it maps X and Y and turns the laser on |
| `axesSelectAnchor` | the one path that selects the anchor, beside `axesSelectHead` |
| `AXIS_UNAVAILABLE` | new NACK `0x18`: an axis the request needs can't be put under control |

## Decisions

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
