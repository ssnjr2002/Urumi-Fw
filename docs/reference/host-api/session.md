# Session

A job on the controller ([jobs](../../system/jobs.md)): a `JobSource` holds
its frames, a `Session` sends them and follows the job until it closes.
[`Link.session()`](link.md#linksession) makes the session.

```ts
import { Link, JobSource } from "urumi-host/link";
```

**Checked against `b1d4db2`.** To see what may have changed since:

```bash
git diff b1d4db2 -- web/src/link/session.ts
```

| Name | Kind |
|---|---|
| [`JobSource`](#jobsource) | class |
| [`Session`](#session-1) | class |
| [`SessionResult`](#sessionresult), [`Fatal`](#fatal) | types |

A session sends only inside a job: the controller refuses a record
(`Nack.ORDER`) unless a job is open and its layer header taken.

# `JobSource`

A job's frames, built from its layers: `JOB_HDR`, one `TOOL_HDR` per
tool, then each layer's `LAYER_HDR`, `TOOL_HDR` and records. The session
also takes from it the frames that resume a job mid-layer.

## Constructor

```ts
new JobSource(layers: readonly JobLayer[], options?: { manual?: boolean })
```

**Parameters**

* `layers`: the layers, from [`buildJob()`](toolpath.md#buildjob).
* `options.manual`: hold each layer until [`release()`](#jobsourcerelease).
  Default false.

**Exceptions**

* `RangeError` if a tool is on two heads, or there are not 1 to
  `JOB_MAX_TOOLS` (4) tools.

**Example**

```ts
const source = new JobSource(job.layers, { manual: true });
```

## Properties

| Property | Type | |
|---|---|---|
| `jobId` | `number` | the id the job header carries: a CRC32 over the job's frames, so the same layers give the same id |
| `manual` | `boolean` | hold each layer until `release()`; may change mid-job |

## Methods

| Method | |
|---|---|
| [`release()`](#jobsourcerelease) | let the next layer go |

### `JobSource.release()`

In manual mode, lets the next layer go. The session's `hold` is
`"release"` while a layer waits for it.

**Syntax**

```ts
release(): void
```

**Return value**

None. Does nothing if every layer has gone.

# `Session`

A job running on the link. Made by
[`Link.session()`](link.md#linksession); nothing is sent until
[`run()`](#sessionrun).

## Properties

| Property | Type | |
|---|---|---|
| `hold` | `Hold \| null` | why the session isn't sending; `null` while it sends or has sent everything |
| `holdText` | `string` | the controller's text for the refusal that started the hold, which says what to do, such as `z travel 3.20 mm over max, zero lower`; `""` with no hold, or a hold that no refusal started |
| `drained` | `boolean` | every frame is acknowledged; the machine may still be cutting |
| `done` | `boolean` | the job is cut: `drained`, and a status taken after the last ACK shows the controller at rest in the job with an empty buffer. It stays open until [`close()`](#sessionclose), which a session made with `closeWhenDone` calls itself. |

```ts
type Hold = "place" | "tool" | "paused" | "refused" | "silent" | "release"
```

| Hold | Starts when | Leave by |
|---|---|---|
| `place` | the job's headers are taken; the controller is in `PLACE` | `place set`, then `place ok` ([commands.md](../commands.md)); the session sees `BUFFERING` |
| `tool` | a layer isn't ready (`Nack.TOOL_CHANGE`): another tool, a Z not zeroed, or heights outside Z's range from the zero; `holdText` says which | do what `holdText` says once the controller is in `TOOL_WAIT`, then [`resume()`](#sessionresume) from the resume point |
| `paused` | `Nack.PAUSED`, a [`pause()`](#sessionpause), or the status shows `PAUSED` | `resume()` |
| `refused` | a resume's layer header didn't name the resume point (`Nack.NO_RESUME`) | `resume()` to retry |
| `silent` | no replies for 3 s | nothing: the session resends by itself, and turns to `paused` if the status shows it |
| `release` | manual mode: the next layer waits, and the controller has cut the ones before it | [`source.release()`](#jobsourcerelease) |

Whatever the session isn't holding for, the status says:
`link.status.reason` is the controller's own view (`RUNNING`, `DWELL`,
`TOOL_CHANGE` …).

## Methods

| Method | |
|---|---|
| [`run()`](#sessionrun) | send the job, or reattach to one whose host was lost; resolve when it closes |
| [`resume()`](#sessionresume) | leave a `paused`, `refused` or `tool` hold |
| [`pause()`](#sessionpause) | pause the job |
| [`close()`](#sessionclose) | close a job at rest |
| [`abort()`](#sessionabort) | abort the job |
| [`stats()`](#sessionstats) | counts so far |

### `Session.run()`

Asks the controller first, then:

| The controller is | `run()` |
|---|---|
| idle | resets the seq and sends the job |
| in a job whose host was lost (`status.hostLost`) | reattaches: `SEQRESET`, then the source's job header, which the controller checks against the job's id. Then it follows the job's stage: holds `place`, `tool` or `paused`, or sends the layers if none has started. For `tool` it waits for `TOOL_WAIT` and sends the resume point's layer header once, which the controller refuses with the hold's reason as `holdText` (`ready, Resume` when the tool is ready) |
| in a job with another id, host lost | fails with `Nack.JOB_MISMATCH`, having sent only the job header |
| in a job whose session is still open | fails with `job-held`, having sent nothing |

It follows the job through its holds and resolves only when the job
leaves the controller. With `closeWhenDone` it calls `close()` once
`done`, again on each look if the `cancel` is refused. If the controller closes the session while it
sends (`Nack.CONN_LOST`, after the host went quiet), it reattaches the same
way and holds as the stage says.

If the link closes first, `run()` rejects with "the link closed" and the
job stays open on the controller, which closes its session and pauses it
if it was cutting.

**Syntax**

```ts
run(): Promise<SessionResult>
```

**Return value**

A [`SessionResult`](#sessionresult). `ok` is true when the job closed by
`close()`, its own included, or `abort()`; false on a fatal error, named by
`fatal`.

**Example**

```ts
const session = link.session(new JobSource(job.layers));
const r = await session.run();
if (!r.ok) show(r.fatal!.by === "host" ? r.fatal!.why : `${names.nack(r.fatal!.nack)} ${r.fatal!.text}`);
```

Coming back to a job after a reload: build the same layers again and run
a new session. The ids match, so it reattaches.

```ts
const session = link.session(new JobSource(job.layers));
const ended = session.run();   // holds "paused"
await session.resume();
await ended;
```

### `Session.resume()`

Leaves a `paused`, `refused` or `tool` hold from the status's resume
point, reattaching first if the controller lost the host during the hold.
The controller checks again, and may refuse.

**Syntax**

```ts
resume(): Promise<boolean>
```

**Return value**

Resolves once the controller has answered the first frame resent: true if
it took it, false if it refused it and the session holds again. Also false
at once if the session isn't held `paused`, `refused` or `tool`, if the
controller isn't in `JOB` (a jog or probe inside the job), or if a `tool`
hold is still in `TOOL_CHANGE`; and false if the session ends first.

**Example**

```ts
if (!(await session.resume())) show(`still ${session.hold ?? "stopped"}`);
```

### `Session.pause()`

Sends `pause`. On `ok` the session holds `paused` once the replies in
flight are in. A pause sent elsewhere is found too, by its NACK or the
status.

**Syntax**

```ts
pause(): Promise<string>
```

**Return value**

The reply line.

### `Session.close()`

Sends `cancel`, which closes a job at rest: a finished one, or one held
paused, placing or at a tool change. `run()` then resolves `ok`.

**Syntax**

```ts
close(): Promise<string>
```

**Return value**

The reply line. Refused while the machine moves; the session carries on,
and `abort()` is the way to stop.

### `Session.abort()`

Sends ABORT, as [`Link.abort()`](link.md#linkabort): brakes if moving,
lifts Z once, closes the job. `run()` then resolves `ok`.

**Syntax**

```ts
abort(): void
```

**Return value**

None. ABORT has no reply.

### `Session.stats()`

**Syntax**

```ts
stats(): SessionStats
```

**Return value**

| Field | |
|---|---|
| `sent` | frames written, resends included |
| `acked` | frames acknowledged |
| `nacks` | NACKs received |
| `retries` | resends |

# `SessionResult`

What [`run()`](#sessionrun) resolves to.

```ts
type SessionResult = SessionStats & {
    ok: boolean;
    fatal?: Fatal;                 // set when ok is false
    lastLayer?: number;            // the job's last layer and record seen,
    lastRecord?: number;           //   for a job that was lost
}
```

# `Fatal`

Why a session failed: the controller refused the job, or the host gave up.

```ts
type Fatal =
    | { by: "controller"; nack: Nack; text: string }
    | { by: "host"; why: "stall" | "crc-limit" | "job-lost" | "job-held" }
```

| `by` | Field | Means |
|---|---|---|
| `controller` | `nack` | the [`Nack`](packets.md#nack) code, named by [`names.nack()`](packets.md#names): any refusal the session neither resends, holds on nor reattaches on, a code this build doesn't know included (`BAD_CURVE`, `OUT_OF_RANGE`, `ORDER`, `BAD_FIELD`, `NOT_HOMED`, `JOB_MISMATCH` for a reattach with another job …) |
| | `text` | the check that failed, in words, such as `"y past max with tool 1"`. For display: match `nack`, never the words. |
| `host` | `why: "stall"` | no reply for too long, outside a job hold |
| | `why: "crc-limit"` | too many `Nack.CRC`: the line is bad |
| | `why: "job-lost"` | the job left the controller without `close()` or `abort()`: a reboot, or a `cancel` from elsewhere while sending |
| | `why: "job-held"` | `run()` found a job open whose session is still open: another host holds it |

None of these cross the wire; the host's reasons are the session's own.
