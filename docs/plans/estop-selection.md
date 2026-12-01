# E-stop and selection: never stuck at none

**Open.** Branch 1 is not started.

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

* The laser shows the anchor is selected. `stop` turns it off; whatever
  selects the anchor turns it on.
* `unstop` ends by applying the default map: the anchor with a laser,
  `defaultHead` without. A node that won't map leaves ALARM `F_UNMAPPED`, as
  at boot.
* A job selects for itself and never needs a selection beforehand:
  placement through `axesSelectAnchor` (fails `no_pointer`), each layer
  through `axesSelectHead`.
* Homing is checked by node (`originValid`), independent of the selection.
* `TOOL_UNAVAILABLE` stays for what config or bus rules out (no head, no A,
  power or laser node down or excluded). `AXIS_UNAVAILABLE` is for an axis
  that can't be controlled now: a head that won't select, a jog on an axis
  the selection lacks.

## Branch 1: `fix/estop-selection`

### Plan

* **Type:** fix. **Depends on:** nothing.
* **Commits, in order:**
  1. `refactor`: `axesSelectAnchor(const char** why)` in `ops/axes_map`, from
     `select anchor` ([cmd/frames.cpp:59-78](../../src/rp2350/core0/controller/cmd/frames.cpp)).
     Used by `cmdSelect`, placement's `selectPointer`
     ([seq/place.cpp:96](../../src/rp2350/core0/controller/seq/place.cpp)) and
     `controllerApplyDefaultMap`
     ([seq/controller.cpp:11](../../src/rp2350/core0/controller/seq/controller.cpp)).
  2. `fix`: `cmdStop` turns the laser off; `cmdUnstop` ends with the default
     map ([cmd/lifecycle.cpp](../../src/rp2350/core0/cmd/lifecycle.cpp)).
  3. `fix`: `JOB_HDR` checks X and Y homed with `originValid` on their nodes,
     as Z already is ([data_plane.cpp:259-268](../../src/rp2350/core0/data_plane.cpp)).
  4. `feat(wire)`: `AXIS_UNAVAILABLE` 0x18. `LAYER_HDR`'s failed head select
     ([data_plane.cpp:448-451](../../src/rp2350/core0/data_plane.cpp)) sends
     `head N not selected: <why>`; CJOG on an axis the selection lacks
     ([ops/cjog.cpp:66-67](../../src/rp2350/core0/ops/cjog.cpp)) sends
     `axis not available for the selection`. Host: `web/src/packets/nack.ts`.
* **Files:** `src/rp2350/core0/ops/axes_map.*`, `ops/frames.*`,
  `controller/cmd/frames.cpp`, `controller/seq/place.cpp`,
  `controller/seq/controller.cpp`, `cmd/lifecycle.cpp`, `data_plane.cpp`,
  `ops/cjog.cpp`, `usb_protocol.h`, `web/src/packets/nack.ts`.
* **Doc pages:** `reference/packets.md`, `reference/host-api/packets.md`,
  `reference/commands.md` (`stop`, `unstop`, `select`), `system/jobs.md`,
  `system/controller.md`, `system/wire.md`.
* **Open:** check that X and Y each have one configured node before relying
  on `originValid`; whether the demo ends a job on `AXIS_UNAVAILABLE` as it
  does on `TOOL_UNAVAILABLE`.
* **Checks:** `pio run -e pico`; `pnpm typecheck`, `pnpm lint`, `pnpm test`
  in `web/`. On the machine: `stop`, `unstop` shows the anchor with the
  laser on, a job starts without a `select`.

### Status

Planned.

### Outcome
