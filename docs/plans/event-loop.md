# Event loop: Core 0 as one queue and one dispatcher

**Open.**

Core 0 is a super loop of nine ticks (`src/rp2350/core0/core0.cpp:173-198`).
Each module polls its own state and keeps its own clock:

* `toolChangeTick` and `placeTick` watch `jobReason` with `started` flags to
  catch a change (`controller/seq/toolchange.cpp:130`,
  `controller/seq/place.cpp:136`).
* A probe leg has its own supervisor beside the runner
  (`ops/probe.cpp:363`), with its own fault path.
* Deadlines are scattered: the jog deadman (`ops/cjog.cpp:124`), the config
  and record timeouts (`data_plane.cpp:665`), the sequence wait
  (`ops/sequence.cpp:68`), the leg poll cadence and deadline
  (`ops/leg.cpp:300-380`), the probe deadline (`ops/probe.cpp:319`).
* A leg poll is a synchronous RPC (`ops/leg.cpp:326`), so a slow node holds
  the pass.

The runner already works this way in miniature (docs/plans/leg-runner.md):
ends are posted to a mailbox, never called back. This plan extends that to
the whole loop. Behaviour does not change: every branch is `refactor/`.

## Decisions

* **Events, run to completion.** Sources (Core 1's facts, the host's input,
  RPC replies, timer expiries, job stage changes, leg and step ends) post
  events to one queue. The loop drains the sources, then dispatches each
  event to completion, events posted meanwhile included.
* **Dispatch goes down the levels.** An event the dispatcher does not route
  to an owner (the runner, the data plane, a timer's owner) goes to the
  context first, then the live sequence. A context may end the sequence
  itself.
* **Contexts are a table.** One `Context` per context: its event handler and
  its teardown. `machineTeardown` and admission read the table; a new
  context is one row.
* **One runner for every leg.** A probe leg is a leg kind whose verdict
  comes from an RPC reply, not from status polls.
* **One timer service** posts an expiry event for each deadline.
* **Command handlers keep their synchronous RPC.** Deferred replies would
  break one line in, one line out. Only leg polls go async.
* **Publish after every event.** No dirty flag: a missed flag would leave the
  host a stale state, and publishing is cheap.
* **A full queue sets `F_FACTS`**, widened from "a Core 1 fact was dropped"
  to "an event was dropped": both lose a verdict, both tear down. No wire
  change. (`F_EVENTS` is taken: it names the event fault mask,
  `ops/machine.h:25`.)
* **Native tests** cover each new piece, as `test_runner` and
  `test_sequence` do today (`platformio.ini:443`).

## Branch 1: `refactor/event-queue`

**Type:** refactor.

**Purpose:** the queue and the dispatcher, with the sources that exist
today moved onto it.

**Files:**

* `src/rp2350/core0/ops/event.{h,cpp}` (new): `Event` (kind and an anonymous
  union), `evPost`, `evPop`, the fixed-size queue.
* `src/rp2350/core0/ops/observe.cpp:36`: `observeTick` becomes a source that
  posts `EV_FACT`; its switch moves to the fact's handler.
* `src/rp2350/core0/ops/runner.cpp:25-36,91-110`: the mailbox becomes the
  queue (`EV_LEG_END`, `EV_STEP_END`); `runnerPop` goes.
* `src/rp2350/core0/ops/sequence.cpp:68-87`: `sequenceTick` becomes
  `sequenceHandle(const Event&)`; the wait clock stays here until branch 4.
  `sequenceRingDrained` posts `EV_STEP_END`.
* `src/rp2350/core0/ops/machine.{h,cpp}`: `F_FACTS` widened; the
  dispatcher, with context handling still the `machineContext` switch.
* `src/rp2350/core0/core0.cpp:173-198`: the loop drains the sources, then
  dispatches. `processSerial`, `dataPlaneTick` and the job and probe ticks
  stay as they are until their branches.
* `test/test_event/` (new); `test/test_runner`, `test/test_sequence` follow
  the mailbox's removal. `platformio.ini:443` `test_filter`.
* `docs/system/controller.md`: Loop and Step, if branch 3 of
  docs/plans/docs-restructure.md has merged; else its Outcome.

**Depends on:** nothing.

**Status:** not started.

## Branch 2: `refactor/context-table`

**Type:** refactor.

**Purpose:** a `Context` per context, so each owns its events and its
teardown.

**Files:**

* `src/rp2350/core0/ops/context.h` (new): `struct Context { id, handle,
  teardown }`.
* `src/rp2350/core0/ops/machine.cpp:57-130`: `contextOpen`, `contextClose`
  and `machineTeardown`'s per-context branches move into the rows;
  `stateOf` (`:134`) and `machineAdmit` (`:178`) keep reading
  `machineContext`.
* Rows: IDLE (the IDLE jog stop), JOB (`planner/queue.cpp:410-425`, the
  abort and its lift), PROBE (`ops/probe.cpp`, restore the binding), HOMING
  (`ops/homing.cpp`).
* Direct writers of `machineContext` go through the table:
  `cmd/lifecycle.cpp:115`, `ops/machine.cpp:223`,
  `planner/queue.cpp:415,424`.
* `test/test_machine/`: teardown per context.
* `docs/system/controller.md`: Context.

**Depends on:** 1.

**Status:** not started.

## Branch 3: `refactor/probe-leg-runner`

**Type:** refactor.

**Purpose:** the probe leg as a runner leg; `probeTick` goes.

**Files:**

* `src/rp2350/core0/ops/leg.{h,cpp}`: a leg kind finished by its RPC's reply
  (`rpcStart`/`rpcFinish`, `ipc/core1_rpc.h:274-286`) rather than by status
  polls, with its verdict from `rpcProbeLegDecode`.
* `src/rp2350/core0/ops/probe.cpp:238-323,363-420`: `probeArmLeg` arms through
  the runner; the verdict (cause, retries, steps, the switch read, the
  retract check) moves to the leg kind; `probeFail` stays.
* The PROBE context's handler (branch 2) consumes `EV_LEG_END` for a probe
  leg and sets `F_PROBE` on a failure. Today a raw leg's end with no
  sequence is dropped (`ops/sequence.cpp:71`); the handler is what lets the
  probe context see its own.
* `src/rp2350/core0/core0.cpp`: `probeTick` removed.
* `test/test_runner/`: a probe leg's success, failure and deadline.
* `docs/system/controller.md`: Step.

**Depends on:** 2.

**Status:** not started.

## Branch 4: `refactor/timer-service`

**Type:** refactor.

**Purpose:** every deadline in one service that posts `EV_TIMER`.

**Files:**

* `src/rp2350/core0/ops/timer.{h,cpp}` (new): `timerArm`, `timerCancel`,
  `timerTick(now)`.
* Moved onto it: the jog deadman (`ops/cjog.cpp:124-140`), the config and
  record timeouts (`data_plane.cpp:665-690`), the sequence wait
  (`ops/sequence.cpp:52-56,76-79`), the leg poll cadence and deadline
  (`ops/leg.cpp:300-345`), the probe leg's deadline (`ops/probe.cpp:310-320`,
  in the runner after branch 3).
* `dataPlaneTick` keeps flushing held ACKs and starting a held jog; it loses
  its clocks.
* `test/test_timer/` (new); `test/test_cjog`, `test/test_sequence` drive the
  clock through the service.
* `docs/system/controller.md`: Loop.

**Depends on:** 1. Runs after 3 so the probe deadline moves once.

**Status:** not started.

## Branch 5: `refactor/job-stage-events`

**Type:** refactor.

**Purpose:** a change of the job's reason is an event; the JOB context
starts `place` and `tool change`.

**Files:**

* `src/rp2350/core0/planner/queue.cpp:432-465`: `plannerJobSwap` and
  `plannerHoldForTool` post `EV_JOB_STAGE`.
* `src/rp2350/core1/emit/follower.cpp:70`: `jobAt` posts a new fact,
  `FACT_JOB_STAGE` (`ipc/core1_facts.h:11-16`), turned into `EV_JOB_STAGE`
  by the fact source. Only the stages Core 0 acts on need it (today:
  `TOOL_CHANGE`, from `:164`).
* The JOB context's handler (branch 2) starts `place` and `tool change`.
* `src/rp2350/core0/controller/seq/toolchange.cpp:103-145`,
  `controller/seq/place.cpp:128-160`: `toolChangeTick` and `placeTick` go,
  with their `started` flags. Their cleanup on the job's close (`active`
  cleared, the dot window off, the head given back) moves to the JOB row's
  teardown and close.
* `src/rp2350/core0/core0.cpp`: both ticks removed.
* `test/test_sequence/`, `test/test_machine/`: a stage event starts its
  sequence once.
* `docs/system/controller.md`: Loop, Sequence.

**Depends on:** 2.

**Status:** not started.

## Branch 6: `refactor/async-leg-poll`

**Type:** refactor.

**Purpose:** a leg poll never waits: it sends, and its verdict is reached
when the reply's event arrives.

**Files:**

* `src/rp2350/core0/ops/leg.cpp:316-380`: `legPollOne` splits into a send
  on `T_LEG_POLL` and a verdict on `EV_RPC_DONE`.
* RPC completion source: a tick that `rpcFinish`es the async transaction in
  flight and posts `EV_RPC_DONE`.
* `src/rp2350/ipc/core1_rpc.cpp:106`: one transaction is in flight at a time
  (`core1_rpc.h:265-270`). `rpcCall` meeting an async poll in flight waits
  for it, hands its reply to the completion source, then starts its own. A
  poll is one status round trip, so the wait is bounded. A probe leg's
  in-flight RPC is not waited on: commands that would meet one are refused
  by admission inside PROBE.
* `test/test_runner/`: polls interleaved with a synchronous call.
* `docs/system/controller.md`: Step, Loop.

**Depends on:** 3, 4.

**Status:** not started.

## Order and overlap

One session, in order 1 to 6; 4 may run beside 2 or 3, but all of them touch
`core0.cpp`, so one at a time is simpler.

Open branches: `feature/park-speed` touches
`controller/seq/home.cpp` and `steps.*`, which no branch here changes; the
`Sequence` interface stays. `refactor/system-controller` (docs) describes
the loop this plan changes: whichever merges second updates
`docs/system/controller.md`.

**Checks per branch:** `pio run -e pico`, `pio test -e native`; branch 5 also
touches Core 1.

**Human scope, after every branch:** behaviour should not change. On the
bench: `home`, a probe (map, legs, end), a job with a tool change and
placement, step and continuous jogs, the jog deadman (release mid-jog),
`stop` mid-leg and mid-job, a config transfer.

## Later

Not branches; recorded so the shape is not lost.

* **A calibration context:** `cal_begin`, jogs, `cal_mark` twice,
  `cal_end`. A `feature/` with its own plan, after branch 2: a context row,
  a `K_IN_CAL` flag (`CmdKind` grows to 16 bits), a published state and a
  reason.
* **Deferred command replies,** if a handler ever needs a long RPC.
