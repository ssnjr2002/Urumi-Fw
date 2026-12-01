# Connection lost: holding the job, and reattaching by job id

**Closed.** All four branches are merged.

Current behaviour: [`system/jobs.md`](../system/jobs.md) (§6, §7); this
plan records how it was built.

Replaces the host watch's dry-queue pause ([host-watch.md](host-watch.md)).
When the host goes away mid-job, the job holds at once in a new reason,
`CONN_LOST`, and only a host that proves it has the same job can take it
back. Branch 2 replaces the reason with a status flag; the Decisions below
are branch 1's.

## Today

* A lost host pauses the job only once its queue runs dry: `enter()` acts on
  `hostLost` in `JOB_BUFFERING` alone
  (`src/rp2350/core1/emit/follower.cpp:133`). With 64 records queued that is
  up to a minute of cutting with no host.
* The host is lost on a DTR drop (held until the job pauses or ends) or after
  3 s of silence (`HOST_TIMEOUT_MS`, `src/rp2350/core0/host_watch.h:13`).
* The lost-host pause lands `JOB_PAUSED`, told apart only by
  `pauseReason` (`PAUSE_HOST`, `src/rp2350/ipc/shared_state.h:204`, set in
  `landHeld()`, `follower.cpp:103`) and the `get pausereason` key.
* The controller keeps the `JOB_HDR` id (`data_plane.cpp:293`) and reports it
  as `get jobid`, but checks nothing with it. A takeover sends no `JOB_HDR`:
  the host compares `get jobid` with its own id (`_takeOver()`,
  `web/src/link/session.ts:532`), and the controller accepts any resume
  `LAYER_HDR` that names its resume point.
* A `JOB_HDR` is refused outside IDLE (`data_plane.cpp:258`).

## Decisions

* **A new job reason, `CONN_LOST`** (`JOB_CONN_LOST = 10`). It is `PAUSED`
  in everything but how it is left: at rest, ring dropped, tool lifted and
  off, a resume point recorded.
* **It is entered when the host is lost,** from any resumable reason:
  `BUFFERING`, `RUNNING`, `DWELL`, `HOLDING` and `PAUSED`.
  * A cutting job brakes, records its resume point, lifts and lands
    `CONN_LOST`, as a pause does, mid-cut if need be.
  * A `PAUSED` job changes reason to `CONN_LOST` in place.
  * `PLACE`, `PREFLIGHT`, `TOOL_CHANGE` and `TOOL_WAIT` are left as they
    are: nothing is cutting, and the operator at the machine carries on.
* **The host is lost** on a DTR drop, at once, or after **5 s** with nothing
  heard, whichever comes first. `HOST_TIMEOUT_MS` becomes 5000. The dry-queue
  rule goes.
* **`CONN_LOST` is left only by reattaching,** or by `cancel` or `abort`,
  which work without one.
* **Reattaching is resending the job's `JOB_HDR`.** In `CONN_LOST`, after a
  `SEQRESET`:
  * a `JOB_HDR` whose id matches the open job's is ACKed, and the reason
    becomes `PAUSED`. The host then resumes as after any pause, with the
    resume `LAYER_HDR`;
  * any other id is refused with `NACK_JOB_MISMATCH`, and the job stays
    `CONN_LOST`.
  * The reattach runs none of the opening: no preflight, ring, box or limit
    checks. It compares the id and changes the reason.
* **Records in `CONN_LOST`** (a `LAYER_HDR`, `TOOL_HDR` or `BEZIER`) are
  refused with `NACK_CONN_LOST`, so a session that froze and thaws learns
  where it stands.
* **Every `CONN_LOST` needs a reattach,** even one from a silence where the
  port stayed open. The host session does it itself: on `NACK_CONN_LOST` or
  a status showing `CONN_LOST`, it resends its `JOB_HDR`, then holds
  `paused`.
* **Text commands in `CONN_LOST`:** reads, `cancel` and `abort` only.
  Unlike `PAUSED`, no write commands (`wzero`, `wclear`, `set`, …): the
  job's frames stay as they were until a host takes it back.
* **A DTR loss in `PLACE` or `TOOL_WAIT`** leaves the reason, but latches:
  those reasons refuse headers with `NACK_CONN_LOST` until a matching
  `JOB_HDR` clears it, keeping the reason; the operator carries on. Without
  this, a new session's `LAYER_HDR` could take over a `TOOL_WAIT` with no id
  check. A silence there doesn't latch: nothing is cutting, and with the
  port still open the next speaker is the same session.
* **`NACK_CONN_LOST` says why and what to do,** for the session that
  receives it: `port closed, reattach with JOB_HDR` or
  `host beat timeout, reattach with JOB_HDR`.
* **Implementation:** the loss raises the existing pause path
  (`pauseRequested`, `follower.cpp`) with a `connLost` flag beside it;
  `plannerLandPaused()` (`core0/planner/queue.cpp`) lands `CONN_LOST`
  when it is set. A job already `PAUSED` changes reason on Core 0 under
  `plannerLock`. `machineAtRest()`, `stepLive()` and `cancel` count
  `CONN_LOST` as at rest; the resume-point check stays `PAUSED`-only.
* **`pausereason` goes:** the reason says why the job is held. `get host`
  and `get dtrdrops` stay.
* **New NACK codes:** `NACK_CONN_LOST` (0x19) and `NACK_JOB_MISMATCH` (0x1A).

## Branch 1: `feature/conn-lost-pico`

* **Type:** feature. **Depends on:** nothing.
* **Purpose:** the controller side: the reason, the immediate hold, and
  reattach by `JOB_HDR`.
* **Files:**
  * `src/rp2350/ipc/shared_state.h`: `JOB_CONN_LOST`; `pauseReason` and
    `PauseReason` go; the `hostLost` comment.
  * `src/rp2350/core0/host_watch.cpp`, `.h`: 5 s; the loss holds until
    `CONN_LOST` is left or the job ends, rather than until the job pauses.
  * `src/rp2350/core1/emit/follower.cpp`: hold on `hostLost` in `RUNNING`,
    `DWELL` and `BUFFERING`, landing `CONN_LOST`; `landHeld()`/`held()` take
    which reason to land.
  * `src/rp2350/core0/ops/observe.cpp` (`held()`) and the `PAUSED` →
    `CONN_LOST` change at rest: where that change is made is a Read finding.
  * `src/rp2350/core0/data_plane.cpp`: the `CONN_LOST` gate before the seq
    guard, the reattach in `acceptJobHdr()`, `NACK_CONN_LOST`; `SEQRESET`
    admitted in `CONN_LOST` (check in Read).
  * `src/rp2350/core0/usb_protocol.h`: the two NACK codes.
  * `src/rp2350/core0/cmd/lifecycle.cpp`: `cancel` and `abort` in
    `CONN_LOST`; `pause` refused there.
  * `src/rp2350/core0/cmd/get.cpp`: `pausereason` goes; the state name for
    reason 10.
  * `controller/` and `control_plane.cpp`: which text commands `CONN_LOST`
    admits, as for `PAUSED`.
* **Docs:** `docs/system/jobs.md` §5 and §6; `docs/system/wire.md` (the
  reason and NACKs); `docs/reference/commands.md` (`get` keys, commands
  admitted).

## Branch 2: `fix/conn-lost-stages`

Found while reading for the host side: branch 1's latch in `PLACE` and
`TOOL_WAIT` doesn't show in the status, so a host can't tell whether to
reattach, and a `JOB_HDR` sent to a job with nothing held is refused as a
new job (`NACK_BAD_STATE`). A reason can't fix that without waiting for a
move to end before it shows. This branch replaces the `CONN_LOST` reason
with a status flag: the port and the session are told apart, and the
session's loss shows at once, whatever the stage.

* **Type:** fix. **Depends on:** branch 1.
* **Vocabulary:** `STATUS_FLAG_HOST_LOST` (`0x04`), beside `BUSY` and
  `PLACED`: the job's session is closed. Reason 10, `CONN_LOST`, goes.
* **Decisions:**
  * **The session closes** when the port closes (DTR drop), in any stage, or
    after 5 s of silence in `RUNNING`, `DWELL`, or `BUFFERING` once a layer
    has opened (`plannerLayerOpened()`, as branch 1): the stages that wait on
    the host's records. Every other stage ignores silence: the port is open,
    so the next speaker is the same session.
  * **The flag shows from the close until a reattach.** The reason stays the
    real stage. A cutting job (`RUNNING`, `DWELL`, or `BUFFERING` once a
    layer has opened) holds at once and lands `PAUSED`, as a pause does; a
    dwell is already at rest, tool off, and its duty clock runs on through
    the pause. A move (a placement route, the tool change's sequence, a jog)
    runs to its end; a stage at rest stays where it is.
  * **While the flag is set:** records but a `JOB_HDR` get
    `NACK_CONN_LOST`; text commands are reads, `cancel` and `abort` only, so
    `place ok`, `mount` and `wzero` wait for a host.
  * **Reattach at any time the flag is set,** mid-move included: `SEQRESET`,
    then the job's `JOB_HDR`. A matching id clears the flag and leaves the
    stage as it is; any other id gets `NACK_JOB_MISMATCH`. A reattach while a
    cut brakes still lands `PAUSED`.
  * **A reopened port alone changes nothing:** the session is back only on
    the reattach.
  * **`get host`** reads the flag: 0 while it is set.
  * **`PAUSED` is no longer swapped** on a loss; it gains the flag.
* **Files:**
  * `src/rp2350/core0/host_watch.cpp`, `.h`: the close rules; the flag
    replaces `dtrHeld` and the reason swaps.
  * `src/rp2350/ipc/shared_state.h`, `src/rp2350/core0/planner/queue.cpp`,
    `.h`: `JOB_CONN_LOST` goes; `plannerLandPaused()` lands `PAUSED` only;
    `connLost` goes if the flag covers it.
  * `src/rp2350/core0/status.cpp`, `usb_protocol.h`: the flag bit.
  * `src/rp2350/core0/data_plane.cpp`: the gate keys on the flag;
    `reattach()` only clears it.
  * `src/rp2350/core0/cmd/lifecycle.cpp`, `ops/machine.cpp`, `cmd/get.cpp`:
    the `CONN_LOST` cases go; text commands gated on the flag.
* **Docs:** `docs/system/jobs.md` §5, §6 and §11; `docs/system/wire.md` (a
  lost host); `docs/reference/packets.md` (status flags, check order, reason
  10 goes); `docs/reference/commands.md` (`host`, reason 10 goes, `cancel`).

## Branch 3: `fix/conn-lost-resume-point`

Found in branch 4's Read phase: a host taking over a job in `TOOL_CHANGE`
or `TOOL_WAIT` can't continue it. For a new layer the controller holds the
`LAYER_HDR` and waits for its `TOOL_HDR` again (`data_plane.cpp:457`), but
nothing reports which layer is held: there is no resume point, and
`plannerExecPoint()` (`planner/queue.cpp:320`) reports the last layer
queued. Only the session that was refused knows, from its window. And in
`PREFLIGHT` nothing reports which `TOOL_HDR`s arrived.

* **Type:** fix. **Depends on:** branch 2.
* **Purpose:** the controller says where every held job continues, so a
  host resumes from the controller's word and never from its own history.
* **Decisions:**
  * **A tool stage has a resume point, as `PAUSED` does.** When a new
    layer's `TOOL_HDR` starts a tool change, the held `LAYER_HDR` is
    dropped; the resume point becomes that layer and its first record, and
    the layer's tool and head become the ones a resume runs on. A tool
    change entered from `PAUSED` keeps the resume point it has.
  * **One way out of every hold:** in `PAUSED`, `TOOL_CHANGE` and
    `TOOL_WAIT`, the status's layer and record, and
    `get resume_layer resume_record`, report the resume point; the host
    leaves by a `LAYER_HDR` naming it, alone, then the records. In
    `TOOL_WAIT` that header leaves only with the tool mounted and zeroed;
    otherwise `NACK_TOOL_CHANGE`, as now. No wire change: today's resume
    header from `PAUSED` already works this way.
  * **A loss in `PREFLIGHT` ends the job,** as a preflight refusal does:
    nothing has moved, and the host opens it again from the start.
  * **Every tool change goes back to `PAUSED`** (Read phase), a new layer's
    too, not `BUFFERING`. The resume header that leaves `TOOL_WAIT` is then
    checked against the resume point as any resume is (`resumesAt`); with
    the held header gone, `BUFFERING` would take a header naming any layer.
    The step happens inside that header's handling: a matching header goes
    on to `BUFFERING`, a wrong one is refused `NACK_NO_RESUME` and leaves the
    job `PAUSED`.
  * **The resume point and tool are set when the change starts,** not when
    the `TOOL_HDR` is refused: with the ring still full the change is only
    pending (`plannerHoldForTool`), the previous layer cuts on, and a pause
    then takes it from the ring on the old tool. A new layer's resume runs
    on the change's tool and head (`wantTool`, `wantHead`), not `curTool`.
* **Files:** `src/rp2350/core0/data_plane.cpp` (`layerTool`,
  `acceptLayer`, the held layer), `src/rp2350/core0/planner/queue.cpp`
  (`plannerResumePoint`, `plannerExecPoint`, `plannerHoldForTool`),
  `src/rp2350/core0/controller/seq/toolchange.cpp` (`backTo`, the resume
  point at the start), `src/rp2350/core0/host_watch.cpp` (`PREFLIGHT`).
* **Docs:** `docs/system/jobs.md` §3, §5, §6, §11 (`TOOL_WAIT` →
  `PAUSED`); `docs/reference/packets.md`; `docs/reference/commands.md`
  (`resume_layer`, `resume_record`).

## Branch 4: `feature/conn-lost-web`

* **Type:** feature. **Depends on:** branch 3, for the resume point in tool
  stages; branch 2, for the flag and the reattach rule.
* **Purpose:** the host side: the flag and NACKs on the wire, the session
  reattaching by `JOB_HDR`, every hold left from the controller's resume
  point, the simulator and the demo.
* **Files:**
  * `web/src/packets/constants.ts`, `status.ts`: the `HOST_LOST` flag.
  * `web/src/packets/nack.ts`: `CONN_LOST`, `JOB_MISMATCH`.
  * `web/src/link/session.ts`: a session reattaches whenever the status
    shows the flag (at takeover, or meeting `NACK_CONN_LOST` while running):
    `SEQRESET`, then the job's `JOB_HDR`, and never a `JOB_HDR` otherwise.
    `_takeOver()` no longer compares `get jobid` or checks the layer.
    `NACK_JOB_MISMATCH` ends the session as a controller NACK
    (`by: "controller"`), and the host reason `"job-mismatch"` goes from
    `Fatal`. The `tool` hold leaves as `paused` does, from the status's
    resume point, not by resending its window.
  * `web/src/transport/sim.ts`: models the flag, the reattach, the two
    NACKs and the resume point in tool stages, with a way for tests to drop
    the host.
  * `web/test/`: takeover with the same id, another id, records refused
    while the flag is set, a reattach mid-move, a thawed session
    reattaching, a takeover in `TOOL_WAIT`.
  * `web/demo/index.js`: shows the flag; the buttons for a job with the flag
    set and no session. Also: `setConnected(false)` calls `offStatus?.()`
    and clears it, so "Show every sample outside a job" keeps updating after
    a reconnect.
* **Docs:** `docs/system/jobs.md` §7; `docs/reference/host-api/session.md`;
  `docs/reference/host-api/packets.md` (the flag, the two NACKs).

### Vocabulary

* `STATUS_FLAG_HOST_LOST` (0x04), `packets/constants.ts`: the status
  flag, as the firmware's.
* `MachineStatus.hostLost`: the job's session is closed. From the
  `STATUS_RSP` flag, or `get host` inverted.
* `Nack.CONN_LOST` (0x19), `Nack.JOB_MISMATCH` (0x1A).
* **Reattach:** `SEQRESET`, then the job's `JOB_HDR`; sent only while the
  flag is set. One path, `_reattach()`, serves the takeover in `run()` and
  a `NACK_CONN_LOST` met while sending.
* `Fatal` `{ by: "host", why: "job-held" }`: `run()` found a job open with
  the flag clear; another session holds it, and nothing is sent.
* `"job-mismatch"` leaves `Fatal`: a wrong id is the controller's
  `{ by: "controller", nack: Nack.JOB_MISMATCH }`.
* `_dropHost(why: "dtr" | "silence")`, `sim.ts`: a test hook that closes
  the sim's session as the host watch does.

### Decisions (Read phase)

* **After a reattach the session follows the stage:** `PAUSED`, or a move
  or brake landing there, holds `paused`; `PLACE` holds `place`;
  `TOOL_CHANGE` and `TOOL_WAIT` hold `tool`; `BUFFERING` before the first
  layer sends the layers from the start.
* **Every hold is left from the controller's resume point** (branch 3), so a
  session that took over continues exactly as the one that was refused.

## Status

* Branch 1: merged. Unblocks branch 2. Its reason 10 and latch are replaced
  by branch 2's flag.
* Branch 2: merged. Unblocks branch 3.
* Branch 3: merged. Unblocks branch 4.
* Branch 4: merged. Closes the plan.

## Outcome: branch 1

* **Deviations.** `BUFFERING` before the first layer header isn't
  resumable, so a loss there doesn't hold; nor does one in `PREFLIGHT` or
  `TOOL_CHANGE`. The `PAUSED` to `CONN_LOST` change is made on Core 0 in
  `hostWatchTick()` (`plannerJobSwap()`), not in `observe.cpp`.
  `follower.cpp` only loses its dry-queue check; `plannerLandPaused()`
  picks the reason from `connLost`.
* **Interface for branch 2.** `JOB_CONN_LOST = 10`; `NACK_CONN_LOST` 0x19,
  text `port closed, reattach with JOB_HDR` or
  `host beat timeout, reattach with JOB_HDR`; `NACK_JOB_MISMATCH` 0x1A, text
  the id sent as 8 hex digits. A `JOB_HDR` with a stale seq is ACKed and
  ignored, so the reattach must follow `SEQRESET`. `get pausereason` is gone.
* **Found while testing.** `CONN_LOST` didn't report its resume point
  (fixed: `held()` in `planner/queue.cpp`). `get host` read 0 in the pass a
  silent host spoke (fixed in `hostWatchHeard()`; built, not yet on the
  machine).
* **Bench (COM8, pen).** Port closed in `PLACE` and `TOOL_WAIT`: latched,
  wrong id refused, right id kept the reason. Port closed mid-cut:
  `CONN_LOST` at once with a lift; reattach gave `PAUSED` at layer 0
  record 3, and the resume cut on. Port closed while `PAUSED`: `CONN_LOST`.
  8 s silent mid-cut: `CONN_LOST` with the timeout text; silent in
  `TOOL_WAIT`: no latch. In `CONN_LOST`, `wzero` refused, `cancel` ended
  the job. The exact onset of the silence hold wasn't timed.
* **Docs.** `reference/packets.md` was also updated (NACK table, reason 10,
  check order); `system/controller.md` got the 5 s only, stamp kept.

## Outcome: branch 2

* **Docs.** `system/jobs.md`, `system/wire.md`, `reference/packets.md` and
  `reference/commands.md`, stamps moved to `baa25da`.
* **Text commands while the session is closed** get `err host_lost`, a new
  error string, except reads, the `K_ANY` rows (`stop`, `seqreset`, `feed`,
  `leg_abort`, `unprobe`) and `cancel`.
* **Native tests:** `test_cjog` (`axisNode`) and `test_machine`
  (`nodeflashClose`) failed to link on `main`, missing a stub each; fixed
  here as a `test:` commit.
* **Bench checks deferred:** the port dropped mid-cut, mid-placement route,
  mid-tool-change sequence and at rest, then reattached; silence in
  `RUNNING`, `DWELL` and `BUFFERING`. Not yet flashed or run on the machine.

## Outcome: branch 3

* **Deviations.** In `TOOL_WAIT` only a `LAYER_HDR` passes the gate; a
  `TOOL_HDR` gets `NACK_TOOL_CHANGE`. A change whose tool is ready by the
  time it starts goes straight to `PAUSED`. The resume point is set in
  `toolchange.cpp`'s `start()` by `plannerToolResume()`; a resume in
  `TOOL_WAIT` runs on `toolChangeWant()`.
* **Interface for branch 4.** The `tool` hold leaves as `paused` does: a
  `LAYER_HDR` at the status's resume point, read in `TOOL_WAIT` (or
  `PAUSED`, which a tool hold can land in directly). `PREFLIGHT` is never
  found after a reattach: a loss there ends the job.
* **Until branch 4 merges,** the web host on `main` sticks at a tool change:
  it resends the refused `TOOL_HDR`, gets `NACK_TOOL_CHANGE`, and holds
  `tool` again. Flash branches 3 and 4 together.
* **Found, left as is.** Between the ring running dry and the next Core 0
  pass, `TOOL_CHANGE` reports the old layer's next record; a host reads the
  resume point in `TOOL_WAIT` only. A resume skips `layerTool()`'s reach
  check, as a resume from `PAUSED` always has; it passed when the
  `TOOL_HDR` was first refused, and `TOOL_WAIT` changes only Z.
* **Tests.** No native test covers the tool change or the data plane, so
  there is no failing-first test. `pio run -e pico` clean, native 207/207.
* **Bench deferred,** with branch 4: a tool change for a new layer and from
  a pause, resumed by the same session and by one that took over; a wrong
  resume header in `TOOL_WAIT`; the port dropped in `PREFLIGHT`.

## Outcome: branch 4

* **Deviations.** A `tool` hold is left by `resume()` from `TOOL_WAIT` or
  `PAUSED` (where a change whose tool was ready lands); it no longer
  resends by itself once the change is past. `resume()` reattaches first if
  the flag was set during a hold, so a session that slept carries on. A
  job reattached in `PLACE` holds `place`, then sends the layers from the
  first; a session never resends the preflight frames.
* **The demo** gets a `flags` row (`busy`, `placed`, `hostLost`) in place
  of a row for the flag alone; with a job held and no session, the job
  line says Start session reattaches, and Pause is disabled.
* **The sim** models the tool change as branch 3: back to `PAUSED`, the
  resume point reported in tool stages, only a `LAYER_HDR` passing in
  `TOOL_WAIT`. A change whose tool is ready by the time it starts is not
  modelled. `_dropHost()` covers `dtr` and `silence`; no session test
  covers a drop in preflight.
* **Found, left as is.** `pnpm typecheck` in a worktree with a junctioned
  `node_modules` fails on pnpm's dependency check, which runs `pnpm
  install`; `npx tsc`, `npx eslint` and `npx vitest` run clean.
* **Tests.** typecheck and lint clean; 681 passed, 1 skipped. The demo was
  not run in a browser.
* **Bench deferred,** with branches 2 and 3, flashed together: a port
  dropped while cutting, in `PLACE`, in `TOOL_WAIT` and in `PREFLIGHT`,
  each taken over by a reloaded demo; a wrong job taken over; a session
  left silent past `HOST_TIMEOUT_MS`.
