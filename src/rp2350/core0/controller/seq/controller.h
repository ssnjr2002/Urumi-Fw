#pragma once

// ─────────────────────────────────────────────────────────────────────────────
// Controller — machine-level decisions made from the config, sitting on top of
// the control plane and driving it through the same entry points a host
// command uses. The config's defaultHead map is its first job; more of what
// web/src/controller does moves here over time (docs/plans/pico-config.md).
// ─────────────────────────────────────────────────────────────────────────────

// Reset the frames (work offsets from the config, no selection), then
// controllerSelectDefault. Without a valid config nothing is requested and the
// machine settles IDLE, unmapped. Runs in the boot sequence after the sweep;
// an accepted CFG_SET reaches it through a soft reset.
void controllerApplyDefaultMap();

// Select the laser anchor, as `select anchor` (X and Y mapped, laser on); with
// no laser, commit the config's defaultHead axis map. Both go through
// axesMapApply, as a host `axes_map` would; a node that does not answer, or is
// not a stepper, leaves the machine in ALARM with F_UNMAPPED. Work offsets are
// kept; nothing is requested with the bus degraded (F_BUS). Needs Core 1
// running (it goes to the bus). Also the end of `unstop`.
void controllerSelectDefault();
