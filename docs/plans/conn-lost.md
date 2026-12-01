# Connection lost: a job reason, and reattaching by job id

**Open.** Branch 1 is merged; branches 2 and 3 are planned.

Replaces the host watch's dry-queue pause ([host-watch.md](host-watch.md)).
When the host goes away mid-job, the job holds at once in a new reason,
`CONN_LOST`, and only a host that proves it has the same job can take it
back.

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
new job (`NACK_BAD_STATE`). Silence also turned `PAUSED` into `CONN_LOST`,
which a takeover would have to wait out. This branch makes every hold
visible as `CONN_LOST`.

* **Type:** fix. **Depends on:** branch 1.
* **Decisions:**
  * **A closed port** (DTR drop) holds every stage in `CONN_LOST` at once,
    `PREFLIGHT`, `PLACE`, `TOOL_CHANGE`, `TOOL_WAIT`, `PAUSED` and
    `BUFFERING` before the first layer header included. A move under way
    (placement, the tool change's) finishes first; a cut brakes and lifts as
    a pause does.
  * **5 s of silence** holds only `BUFFERING` (once a layer has opened),
    `RUNNING` and `DWELL`: the stages that cut and wait on the host's
    records. `HOLDING` isn't among them: a pause under way lands `PAUSED`.
    Every other stage ignores silence: the port is open, so the next speaker
    is the same session.
  * **A reattach returns the job to the stage it was held from;** a cut held
    mid-way comes back `PAUSED`. Any other id: `NACK_JOB_MISMATCH`.
  * **The invisible latch goes:** `CONN_LOST` is the only held state.
    Records get `NACK_CONN_LOST`; text commands are reads, `cancel` and
    `abort` only, so `place ok`, `mount` and `wzero` wait for a host.
* **Files:**
  * `src/rp2350/core0/host_watch.cpp`, `.h`: the two rules above; `dtrHeld`
    no longer refuses with the reason kept.
  * `src/rp2350/core0/planner/queue.cpp`, `.h`: keep the stage a hold came
    from, and land it again on reattach.
  * `src/rp2350/core0/data_plane.cpp`: `reattach()` restores that stage.
  * Where `PLACE`, `TOOL_CHANGE` and `PREFLIGHT` moves end
    (`controller/seq/place.cpp`, `controller/seq/toolchange.cpp`): land
    `CONN_LOST` once at rest. Where exactly is a Read finding.
* **Docs:** `docs/system/jobs.md` §6 and §11; `docs/reference/packets.md`
  (the check order); `docs/reference/commands.md` (`host`).

## Branch 3: `feature/conn-lost-web`

* **Type:** feature. **Depends on:** branch 2, for the reattach rule.
* **Purpose:** the host side: the reason and NACKs on the wire, the session
  reattaching by `JOB_HDR`, the simulator and the demo.
* **Files:**
  * `web/src/packets/status.ts`: `JobReason.CONN_LOST`.
  * `web/src/packets/nack.ts`: `CONN_LOST`, `JOB_MISMATCH`.
  * `web/src/link/session.ts`: a session reattaches whenever the status
    shows `CONN_LOST` (at takeover, or meeting `NACK_CONN_LOST` while
    running): `SEQRESET`, then the job's `JOB_HDR`, and never a `JOB_HDR`
    otherwise. `_takeOver()` no longer compares `get jobid` or checks the
    layer; a job showing `PAUSED` is resumed as usual.
    `NACK_JOB_MISMATCH` ends the session as a controller NACK
    (`by: "controller"`), and the host reason `"job-mismatch"` goes from
    `Fatal`.
  * `web/src/transport/sim.ts`: models `CONN_LOST`, the reattach and the two
    NACKs, with a way for tests to drop the host.
  * `web/test/`: takeover with the same id, another id, records refused in
    `CONN_LOST`, a thawed session reattaching.
  * `web/demo/index.js`: the reason's name; the buttons for a job held
    `CONN_LOST` with no session. Also: `setConnected(false)` calls
    `offStatus?.()` and clears it, so "Show every sample outside a job"
    keeps updating after a reconnect.
* **Docs:** `docs/system/jobs.md` §7; `docs/reference/host-api/session.md`.

## Status

* Branch 1: merged. Unblocks branch 2.
* Branch 2: planned.
* Branch 3: planned. Its worktree, `../urumi-conn-lost-web`, was made early
  from `37b28c6` and is unchanged; rebase it onto `main` once branch 2
  merges.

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
