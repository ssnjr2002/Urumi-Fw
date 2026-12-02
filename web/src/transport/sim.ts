/**
 * transport/sim.ts — in-process fake Pico (a Transport; docs/system/wire.md).
 *
 * Answers text commands per the admission in docs/reference/commands.md AND
 * "runs" streamed BEZIER records as a job, opened by a LAYER_HDR (its tool
 * checked against the mounts only with `tools`): JOB.BUFFERING until enough is
 * queued, then RUNNING, each record taking `recordMs` and landing the head on
 * its end point; a dry ring goes back to BUFFERING. `jog` and held jogs move
 * too, as JOGGING. pause drops the ring, keeping the record it stopped at; a
 * layer header naming it buffers again; cancel and abort drop it. A test double — not real-time accurate, and no planning.
 *
 * This is the backend that lets vitest exercise backpressure, coalesced ACKs,
 * open sessions, step and continuous jogs, status-during-stream and abort — all
 * without hardware. The SimTransport implements the Transport interface, so a
 * Link constructed over it works identically to one over a real port.
 *
 * The executor is a setInterval timer, and JS's run-to-completion is its lock:
 * every write() and every executor tick runs atomically with respect to each
 * other, because they cannot interleave on one event loop.
 */

import type { Transport } from "./index.js";
import type { ByteSink } from "./attach.js";
import {
    MAGIC_ACK,
    MAGIC_JOG_ACK,
    MAGIC_ABORT,
    MAGIC_SEQRESET,
    MAGIC_STATUS_REQ,
    MAGIC_BEZIER,
    BEZIER_SIZE,
    BEZIER_SEQ_OFFSET,
    MAGIC_LAYER_HDR,
    LAYER_HDR_SIZE,
    MAGIC_JOB_HDR,
    JOB_HDR_SIZE,
    MAGIC_TOOL_HDR,
    TOOL_HDR_SIZE,
    MAGIC_CJOG,
    MAGIC_CJOG_STOP,
    CJOG_SIZE,
    CJOG_SPEED_ONE,
    CJOG_DEADMAN_MS,
} from "../packets/constants.js";
import { Nack, packJogNack, packNack } from "../packets/nack.js";
import {
    MachineState,
    MachineContext,
    Fault,
    JobReason,
    NO_LAYER,
    axisMask,
    packStatusRsp,
} from "../packets/status.js";
import { crc8 } from "../packets/crc.js";

/** `new SimTransport(options)`; docs/reference/host-api/transport.md lists them. */
export interface SimOptions {
    ringSize?: number;
    ackCoalesceMax?: number;
    frameMs?: number;
    /**
     * Bus ids that answer a relay. An id outside this set relays and times out,
     * exactly like a missing node on real RS485 — which is what makes
     * `axes_map` able to fail partway (`err node <id> timeout`).
     */
    busNodes?: readonly number[];
    /**
     * Commit this map at boot, as the firmware's controller does with the
     * config's defaultHead map. Without it the sim boots IDLE and unmapped, as
     * the firmware does with no config (core0.cpp).
     */
    axesMap?: readonly (number | null)[];
    /** Continuous- and step-jog rate at 1× speed, steps/s on each moving axis. */
    cjogStepsPerS?: number;
    /**
     * The Pico's signed steps per unit on X, Y, Z, A (negative on an invertDir
     * axis), which turn a `jog` distance into steps. Default 1: units are steps.
     */
    jogSpm?: readonly number[];
    /**
     * X and Y travel, [lo, hi] steps, for a continuous jog to stop at. Without
     * it a jog runs until released.
     */
    cjogTravel?: readonly [readonly [number, number], readonly [number, number]];
    /** Allow a continuous jog on an unhomed axis (the config's jogUnhomed). */
    jogUnhomed?: boolean;
    /** How long one BEZIER record takes to run, ms. Default frameMs. */
    recordMs?: number;
    /** Queued time that ends BUFFERING, ms (follower.cpp: 1 s). */
    bufferMs?: number;
    /** Quiet time after the last record that ends BUFFERING, ms (follower.cpp: 500). */
    bufferIdleMs?: number;
    /**
     * Check a layer header's tool against what is mounted, as JT has it: a
     * tool not mounted on the header's head, or that head without a Z zero,
     * stops for a change (TOOL_CHANGE for `toolChangeMs`, then TOOL_WAIT),
     * NACKing TOOL_CHANGE; in TOOL_WAIT a layer header at the resume point,
     * with the tool mounted and zeroed, resumes the job.
     * `mount <head> <tool>` and `wzero z` work it. Off: headers are not checked.
     */
    tools?: { mounted?: Readonly<Record<number, number>>; zeroed?: readonly number[] };
    /** How long a tool change moves before TOOL_WAIT, ms. Default 2 frames. */
    toolChangeMs?: number;
}

/** `get jogging=` values (shared_state.h RingOwner); the sim has no `goto`, so no 3 (GOTO). */
const JOGGING_STEP = 1;
const JOGGING_CONT = 2;
/** cmd/axis.cpp JOG_MAX_QUEUED. */
const JOG_MAX_QUEUED = 4;

/** Provisional bus-address ceiling — control_plane.cpp BUS_ADDR_MAX. */
const BUS_ADDR_MAX = 8;
/** Stream-byte motion slots (X/Y/Z/A) — control_plane.cpp MOTION_SLOTS. */
const MOTION_SLOTS = 4;
/** The `get` keys the Sim models (Sim._getKey). */
const SIM_GET_KEYS = [
    "state", "ctx", "enabled", "homed", "faults", "job", "latched",
    "probed", "pz", "pos", "jogging", "jobid", "busy", "placed", "host",
] as const;

/** Text commands a closed session still takes (control_plane.cpp: reads, `stop`, `cancel`). */
const HOST_LOST_ALLOWS = new Set(["ping", "get", "stop", "cancel", "reset", "rst", "seqreset"]);

export class SimTransport implements Transport {
    readonly ringSize: number;
    readonly ackCoalesceMax: number;
    readonly frameMs: number;

    /** Ids that answer a relay (everything else times out). */
    readonly busNodes: ReadonlySet<number>;

    /** Unmapped is not an alarm: an empty map boots IDLE (core0.cpp). */
    state: MachineState = MachineState.IDLE;
    /** The fault mask (Fault bits). */
    faults = 0;
    /**
     * Only JOB is modelled: opened by the first header, closed by `cancel`,
     * ABORT and `stop`. A jog inside TOOL_WAIT runs with state JOGGING.
     */
    context: MachineContext = MachineContext.IDLE;
    /** What the job is doing; meaningful only while the context is JOB. */
    job: JobReason = JobReason.BUFFERING;
    /** The open job's id, from its JOB_HDR (data_plane.cpp keeps it the same way). */
    jobId = 0;
    /** In PLACE: `place set` has been given. */
    placeSet = false;
    /** Sign off placement by itself, for a test about what follows it. */
    skipPlace = false;
    /**
     * DERIVED, per slot. Never assign it directly — call `_rederiveHomed()`.
     * The firmware holds the datum against the NODE (`nodeOrigin`/`nodeHomed`
     * in core0/position.cpp) and rebuilds this mask from the incoming node on
     * every bind, which is what lets a head that was homed earlier come back
     * homed after a re-bind instead of needing to re-home.
     *
     * The sim used to hold it per slot and leave it untouched across a rebind,
     * so `axis_map 1 2 3 4` → setorigin → `axis_map 1 2 5 6` reported head 1's
     * never-datumed Z as homed. Backwards from the machine, and on the exact
     * property the axis map exists to get right.
     */
    axesHomed = 0;
    axesEnabled = 0;

    /** Bus ids enabled, mapped or not — what STATUS_RSP's nodeEnabled reports. */
    nodeEnabled = new Set<number>();

    /** Bus ids holding a valid datum — the truth `axesHomed` is derived from. */
    nodeHomed = new Set<number>();

    /**
     * Stored probe contact height per bus id (`setprobe`). Reported only while
     * the node is also in `nodeHomed`, which models every datum loss clearing it.
     */
    nodeProbe = new Map<number, number>();

    /**
     * Bus ids standing on their limit switch, and the per-slot view of it.
     * Node-framed for the same reason the datum is: a switch belongs to a
     * motor, not to a stream slot (core0/position.cpp).
     */
    nodeLatched = new Set<number>();
    axesLatched = 0;

    /**
     * The home in flight, if any. A crude model of the node-run sequence: the
     * node decides seek-vs-retract from ONE read of its own switch at arm time
     * and does not report which (docs/homing.md §1.2), so that read is all this
     * needs to reproduce the behaviour the host sequencer keys off.
     *
     * Deliberately not a step-by-step simulation. What the host has to get
     * right is the arm/poll/verdict protocol and the alternation of terminal
     * states, and this reproduces those exactly; how long the axis takes to
     * arrive is not something the host reasons about.
     */
    homing: { node: number; retract: boolean; park: boolean; until: number } | null = null;

    /** Wall-clock ms a modelled home leg takes. Short — it is not the point. */
    homingLegMs = 60;
    pos: [number, number, number, number] = [0, 0, 0, 0];

    /** Diagnostic: how many reply frames the sim has fed into the demux. */
    framesReplied = 0;

    private demux: ByteSink | null = null;
    private expectedSeq = 0; // mirrors the firmware's expectedSeq
    private pendingAcks = 0; // accepted but not yet flushed
    private aborting = false; // abort barrier (see MAGIC_ABORT)

    /**
     * The committed axis map: slotNode[i] is the bus id bound to stream slot i,
     * or null for unbound (control_plane.cpp `slotNode[]`, SLOT_NONE = 0xFF).
     * Core-0-local on the firmware, so it is NOT in STATUS_RSP — the host reads
     * it back with the no-arg `axis_map` (§8).
     */
    slotNode: (number | null)[] = [null, null, null, null];

    /**
     * Peripheral state, keyed by bus id (servos by `node:idx`). Held so a demo
     * or test can assert what the machine was actually told — the firmware's
     * relays are fire-and-check-ACK and report nothing back.
     */
    knifeOsc = new Map<number, boolean>();
    knifeBlower = new Map<number, number>();
    vacPump = new Map<number, boolean>();
    vacServo = new Map<string, boolean>();

    /** The job's ring: each queued record's end point, machine mm, and number. */
    private motion: Array<{ x: number; y: number; layer: number; record: number }> = [];
    /** The record the next BEZIER is (the last layer header's, counted on). */
    private curLayer = 0;
    private preCount = 0; // this job's tool headers: promised, and the ids taken
    private preIds: number[] = [];
    private heldLayer: { layer: number; record: number } | null = null; // waiting on its TOOL_HDR
    private layerOpen = false;
    private curHead = 0; // the open layer's
    private curTool = 0;
    private toolWant: { head: number; tool: number } | null = null; // the tool change's head and tool
    private lostWhy: string | null = null; // the job's session is closed (host_watch.cpp)
    private reattachHeld = false; // reattached into a tool hold: the next TOOL_WAIT layer header is refused with its reason
    /** Refuse this tool's preflight header, as the Pico would for its bbox or head. */
    refuseTool: { tool: number; code: Nack; text?: string } | null = null;
    private nextRecord = 0;
    /** Where a paused job resumes. */
    private resumeAt: { layer: number; record: number } | null = null;
    private timeCredit = 0; // banked sim-ms not yet spent
    private lastRecordMs = 0;
    readonly recordMs: number;
    readonly bufferMs: number;
    readonly bufferIdleMs: number;

    // Tool change (opts.tools): head → mounted tool, heads with a Z zero.
    readonly checkTools: boolean;
    readonly toolChangeMs: number;
    readonly mounted = new Map<number, number>();
    readonly zeroed = new Set<number>();
    private toolHead = 0; // the stop's selected head, which `wzero z` zeroes
    private toolChangeAt = 0;

    private timer: ReturnType<typeof setInterval> | null = null;

    // Continuous jog (data_plane.cpp acceptCjog). The sim models no braking:
    // a stop or a new direction takes effect at once.
    readonly cjogStepsPerS: number;
    readonly cjogTravel: SimOptions["cjogTravel"];
    readonly jogUnhomed: boolean;
    readonly jogSpm: readonly number[];
    private cjogDir = [0, 0, 0, 0];
    private cjogSpeed = CJOG_SPEED_ONE;
    private cjogHeld = false; // packets keep arriving for cjogDir
    private cjogMoving = false; // not yet at the end of travel
    private cjogLastMs = 0;
    private cjogFrac = [0, 0, 0, 0]; // sub-step progress
    // Step jogs (`jog`): queued single-axis moves, run in order.
    private jogQueue: Array<{ k: number; left: number; rate: number }> = [];
    private jogFrac = 0;

    constructor(opts: SimOptions = {}) {
        this.ringSize = opts.ringSize ?? 64;
        this.ackCoalesceMax = opts.ackCoalesceMax ?? 8;
        this.frameMs = opts.frameMs ?? 40;
        this.busNodes = new Set(opts.busNodes ?? [1, 2, 3, 4]);
        this.cjogStepsPerS = opts.cjogStepsPerS ?? 2000;
        this.cjogTravel = opts.cjogTravel;
        this.jogUnhomed = opts.jogUnhomed ?? false;
        this.jogSpm = opts.jogSpm ?? [1, 1, 1, 1];
        this.recordMs = opts.recordMs ?? this.frameMs;
        this.bufferMs = opts.bufferMs ?? 1000;
        this.bufferIdleMs = opts.bufferIdleMs ?? 500;
        this.checkTools = opts.tools !== undefined;
        this.toolChangeMs = opts.toolChangeMs ?? 2 * this.frameMs;
        for (const [h, t] of Object.entries(opts.tools?.mounted ?? {})) this.mounted.set(Number(h), t);
        for (const h of opts.tools?.zeroed ?? []) this.zeroed.add(h);
        if (opts.axesMap) {
            for (let i = 0; i < MOTION_SLOTS; i++) this.slotNode[i] = opts.axesMap[i] ?? null;
            this.state = MachineState.IDLE;
            this.faults = 0;
        }
        this.timer = setInterval(() => this._tick(), this.frameMs);
        // Don't hold the event loop open — a test's vitest worker should exit
        // when the test completes. The timer is unref'd where supported.
        if (typeof this.timer === "object" && "unref" in this.timer) {
            (this.timer as { unref: () => void }).unref();
        }
    }

    /** Attach the demux the Sim feeds replies into (Link calls this on open). */
    attach(demux: ByteSink): void {
        this.demux = demux;
    }

    private reply(data: Uint8Array): void {
        this.framesReplied++;
        this.demux?.feed(data);
    }

    // ── Transport surface ───────────────────────────────────────────────────────

    write(data: Uint8Array): Promise<void> {
        if (data.length === 0) return Promise.resolve();

        // The Writer may hand a BATCH of frames, not one packet, so split before
        // dispatching. Text lines and STATUS_REQ are always written alone.
        const first = data[0]!;
        if (first < 0x80 && this._isTextLine(data)) {
            const line = new TextDecoder().decode(data).trim();
            if (line) this.reply(new TextEncoder().encode(this._handle(line) + "\n"));
            return Promise.resolve();
        }

        if (data.length === 1 && first === MAGIC_ABORT) {
            // The sim has no step loop to ramp, so it models the OUTCOME:
            // motion ends, the ring is discarded, position is kept. The ramp
            // distance the real machine would still travel is not simulated.
            this.motion = [];
            this.timeCredit = 0;
            this.jogQueue = [];
            this.aborting = true;
            if (this.state === MachineState.JOB || this.state === MachineState.JOGGING) {
                this.state = MachineState.IDLE;
            }
            this.context = MachineContext.IDLE;
            this.aborting = false;
            return Promise.resolve();
        }

        if (data.length === 1 && first === MAGIC_CJOG_STOP) {
            this._cjogStop();
            return Promise.resolve();
        }

        if (data.length === 1 && first === MAGIC_SEQRESET) {
            this.expectedSeq = 0;
            this.pendingAcks = 0;
            this.reply(new Uint8Array([MAGIC_ACK, 0, 0]));
            return Promise.resolve();
        }

        if (data.length === 1 && first === MAGIC_STATUS_REQ) {
            this.reply(
                packStatusRsp({
                    state: this.state,
                    faults: this.faults,
                    reason: this._reason(),
                    nodeEnabled: this._nodeEnabled(),
                    nodeHomed: this._nodeHomedMask(),
                    // No frames: the work origin is the machine's, head 0 selected.
                    selection: 0,
                    tools: [this.mounted.get(0) ?? 0, this.mounted.get(1) ?? 0],
                    wpos: [0, 1, 2, 3].map((k) =>
                        this.axesHomed & (1 << k) ? this.pos[k]! / this.jogSpm[k]! : NaN) as
                        [number, number, number, number],
                    bufCount: this.motion.length,
                    layer: this._execPoint()?.layer,
                    record: this._execPoint()?.record,
                    context: this.context,
                    busy: this._busy(),
                    placed: this._placed(),
                    hostLost: this._hostLost(),
                }),
            );
            return Promise.resolve();
        }

        // A batch of packets — split by each one's magic and dispatch.
        for (let off = 0; off < data.length; ) {
            const m = data[off];
            const size = m === MAGIC_BEZIER ? BEZIER_SIZE
                : m === MAGIC_LAYER_HDR ? LAYER_HDR_SIZE
                : m === MAGIC_JOB_HDR ? JOB_HDR_SIZE
                : m === MAGIC_TOOL_HDR ? TOOL_HDR_SIZE
                : m === MAGIC_CJOG ? CJOG_SIZE
                : 0;
            if (size === 0 || off + size > data.length) break; // unframeable — drop the rest
            const pkt = data.subarray(off, off + size);
            if (m === MAGIC_BEZIER || m === MAGIC_LAYER_HDR || m === MAGIC_JOB_HDR || m === MAGIC_TOOL_HDR) this._writeRecord(pkt);
            else if (m === MAGIC_CJOG) this._writeCjog(pkt);
            off += size;
        }
        this._flushAck(); // end of batch == the firmware's drain-empty flush
        return Promise.resolve();
    }

    read(): AsyncIterable<Uint8Array> {
        // The Sim has no raw byte stream — replies are fed straight into the
        // demux via `reply()`. The Link's read loop pumps this, consumes nothing
        // (chunks arrive synchronously through `write`), and exits on close.
        // An arrow-captured `this` (no `this` alias) closes over the instance.
        const readLoop = async function* (sim: SimTransport): AsyncGenerator<Uint8Array> {
            while (!sim._closed) {
                await new Promise<void>((r) => {
                    sim._readWaiters.push(r);
                });
                // The Sim feeds replies directly into the demux via write();
                // there is no byte chunk to yield. Loop until close drains the
                // waiters and exits.
                yield new Uint8Array(0);
            }
        };
        return { [Symbol.asyncIterator]: () => readLoop(this) };
    }
    private _closed = false;
    private _readWaiters: Array<() => void> = [];

    async close(): Promise<void> {
        this._closed = true;
        if (this.timer) clearInterval(this.timer);
        this.timer = null;
        for (const w of this._readWaiters) w();
        this._readWaiters = [];
    }

    // ── coalesced ACKs (mirrors data_plane.cpp) ────────────────────────────────
    // The ACK is cumulative: one frame confirms every packet accepted since the
    // last flush. Deferring them is what the firmware does; the sim does it too
    // so the host suites actually exercise the multi-packet advance rather than
    // only ever seeing +1 deltas.

    private _flushAck(): void {
        if (this.pendingAcks > 0) {
            this.pendingAcks = 0;
            this.reply(new Uint8Array([MAGIC_ACK, this.expectedSeq, 0]));
        }
    }

    private _markAck(): void {
        this.pendingAcks++;
        if (this.pendingAcks >= this.ackCoalesceMax) {
            this.pendingAcks = 0;
            this.reply(new Uint8Array([MAGIC_ACK, this.expectedSeq, 0]));
        }
    }

    // ── continuous jog (mirrors data_plane.cpp acceptCjog / cjogTick) ──────────

    private _writeCjog(data: Uint8Array): void {
        if (crc8(data, 0, CJOG_SIZE - 1) !== data[CJOG_SIZE - 1]) return; // corrupt — drop
        const dv = new DataView(data.buffer, data.byteOffset, data.byteLength);
        const d = [dv.getInt8(1), dv.getInt8(2), dv.getInt8(3), dv.getInt8(4)];
        const speed = data[5]!;
        const bad = d.some(v => v < -1 || v > 1);
        if (bad || speed === 0) return this._jogNack(Nack.BAD_FIELD);
        const sets = Number(d[0] !== 0 || d[1] !== 0) + Number(d[2] !== 0) + Number(d[3] !== 0);
        if (sets > 1) return this._jogNack(Nack.MIXED_AXES);

        this.cjogLastMs = Date.now();
        if (sets === 0) return this._cjogStop();
        if (this.cjogHeld && d.every((v, k) => v === this.cjogDir[k])) return; // a repeat

        const jogging = this.state === MachineState.JOGGING;
        if (this.state !== MachineState.IDLE && !jogging && !this._toolWait()) {
            // A job at rest (PAUSED) refuses as bad_state, as on the Pico.
            const moving = this.state === MachineState.JOB && this.job !== JobReason.PAUSED;
            const busy = moving || this.state === MachineState.HOMING ||
                this.state === MachineState.TRAVERSE;
            return this._jogNack(busy ? Nack.BUSY : Nack.BAD_STATE);
        }
        for (let k = 0; k < MOTION_SLOTS; k++) {
            if (d[k] !== 0 && !(this.axesHomed & (1 << k)) && !this.jogUnhomed) {
                return this._jogNack(Nack.NOT_HOMED);
            }
        }
        if (!this._cjogRoom(d)) {
            this._cjogStop();
            return this._jogNack(Nack.OUT_OF_RANGE);
        }
        this.jogQueue = [];
        this.cjogDir = d;
        this.cjogSpeed = speed;
        this.cjogHeld = this.cjogMoving = true;
        this.cjogFrac = [0, 0, 0, 0];
        this.state = MachineState.JOGGING;
        this.reply(new Uint8Array([MAGIC_JOG_ACK]));
    }

    private _nack(code: Nack, text = ""): void {
        this.reply(packNack(code, text));
    }

    private _jogNack(code: Nack): void {
        this.reply(packJogNack(code));
    }

    /** Some travel left on every moving axis; Z and A have no travel model. */
    private _cjogRoom(dir: readonly number[]): boolean {
        if (!this.cjogTravel) return true;
        return dir.every((v, k) => {
            if (k >= 2) return true;
            const [lo, hi] = this.cjogTravel![k]!;
            return v === 0 || (v > 0 ? this.pos[k]! < hi : this.pos[k]! > lo);
        });
    }

    private _cjogStop(): void {
        this.cjogHeld = this.cjogMoving = false;
        if (this.state === MachineState.JOGGING) this.state = this._restState();
    }

    /** The one job a jog may run inside: TOOL_WAIT (K_STEP | K_IN_TOOL). */
    private _toolWait(): boolean {
        return this.state === MachineState.JOB && this.job === JobReason.TOOL_WAIT;
    }

    /** Where a jog ends: back in the job it ran inside, or IDLE. */
    private _restState(): MachineState {
        return this.context === MachineContext.JOB ? MachineState.JOB : MachineState.IDLE;
    }

    private _tickCjog(frameS: number): void {
        if (this.cjogHeld && Date.now() - this.cjogLastMs > CJOG_DEADMAN_MS) {
            this._cjogStop();
            return;
        }
        if (!this.cjogMoving) return;
        const run = (this.cjogStepsPerS * this.cjogSpeed) / CJOG_SPEED_ONE * frameS;
        let ended = false;
        for (let k = 0; k < MOTION_SLOTS; k++) {
            const v = this.cjogDir[k]!;
            if (v === 0) continue;
            this.cjogFrac[k]! += run;
            const n = Math.floor(this.cjogFrac[k]!);
            this.cjogFrac[k]! -= n;
            let p = this.pos[k]! + v * n;
            if (this.cjogTravel && k < 2) {
                const [lo, hi] = this.cjogTravel[k]!;
                if (p <= lo || p >= hi) { p = Math.min(hi, Math.max(lo, p)); ended = true; }
            }
            this.pos[k] = p;
        }
        // At the end of travel the jog stops but stays held: repeats stay silent.
        if (ended) {
            this.cjogMoving = false;
            this.state = this._restState();
        }
    }

    // ── step jog (mirrors cmd/axis.cpp cmdJog; the planner's ring) ────────────

    /** `jog <axis> <dist> [scale]`. Joins a running step jog, up to JOG_MAX_QUEUED. */
    private _jog(args: readonly string[]): string {
        const name = (args[0] ?? "").toLowerCase();
        const k = name.length === 1 ? "xyza".indexOf(name) : -1;
        const dist = Number(args[1]);
        const scale = args[2] === undefined ? 1 : Number(args[2]);
        if (k < 0 || !Number.isFinite(dist) || dist === 0 ||
            !(scale > 0) || !Number.isFinite(scale)) return "err usage";
        const stepping = this.state === MachineState.JOGGING && this.jogQueue.length > 0;
        const placing = this.context === MachineContext.JOB && this.job === JobReason.PLACE;
        if (placing ? (this.placeSet || k >= 2 || (this.state !== MachineState.JOB && !stepping))
                    : (this.state !== MachineState.IDLE && !stepping)) return "err bad_state";
        if (!(this.axesHomed & (1 << k)) && !this.jogUnhomed) return "err not_homed";
        if (this.jogQueue.length >= JOG_MAX_QUEUED) return "err busy";
        const steps = Math.round(dist * this.jogSpm[k]!);
        if (steps === 0) return `ok ${this.jogQueue.length}`;
        this.jogQueue.push({ k, left: steps, rate: this.cjogStepsPerS * scale });
        this.state = MachineState.JOGGING;
        return `ok ${this.jogQueue.length}`;
    }

    private _tickJog(frameS: number): void {
        const j = this.jogQueue[0];
        if (!j) return;
        this.jogFrac += j.rate * frameS;
        const n = Math.min(Math.floor(this.jogFrac), Math.abs(j.left));
        this.jogFrac -= n;
        const sign = Math.sign(j.left);
        this.pos[j.k] = this.pos[j.k]! + sign * n;
        j.left -= sign * n;
        if (j.left !== 0) return;
        this.jogQueue.shift();
        if (this.jogQueue.length === 0) {
            this.jogFrac = 0;
            if (this.state === MachineState.JOGGING) this.state = this._restState();
        }
    }

    /**
     * BEZIER and header ingest (data_plane.cpp + queue.cpp admit): CRC and seq
     * checked, then gated like the firmware. A job header opens the job from
     * IDLE; a layer header is held for its tool header, or resumes a paused job
     * if it names where it stopped; a BEZIER needs a layer open. Homing and the
     * bbox are not modelled: `refuseTool` stands in for a preflight refusal.
     */
    private _writeRecord(data: Uint8Array): void {
        const size = data.length;
        if (crc8(data, 0, size - 1) !== data[size - 1]) return; // corrupt — drop
        // A closed session takes nothing until the job's own JOB_HDR reattaches it.
        if (this._hostLost()) {
            if (data[0] !== MAGIC_JOB_HDR) {
                this._flushAck();
                return this._nack(Nack.CONN_LOST, this.lostWhy!);
            }
            if (data[BEZIER_SEQ_OFFSET] !== this.expectedSeq) {
                this.pendingAcks = 0;
                this.reply(new Uint8Array([MAGIC_ACK, this.expectedSeq, 0]));
                return;
            }
            const id = new DataView(data.buffer, data.byteOffset, data.byteLength).getUint32(3, true);
            if (id !== this.jobId) return this._nack(Nack.JOB_MISMATCH, id.toString(16).padStart(8, "0"));
            this.lostWhy = null;
            this.reattachHeld = this.job === JobReason.TOOL_CHANGE || this.job === JobReason.TOOL_WAIT;
            this.expectedSeq = (this.expectedSeq + 1) & 0xff;
            this._markAck();
            return;
        }
        // A stale retransmit after a go-back is ACKed but not queued again.
        if (data[BEZIER_SEQ_OFFSET] !== this.expectedSeq) {
            this.pendingAcks = 0; // immediate: the host's resync signal
            this.reply(new Uint8Array([MAGIC_ACK, this.expectedSeq, 0]));
            return;
        }
        // A paused job gets its own NACK so the host holds rather than fails.
        // ALARM lands in BAD_STATE, which is how every alarm refuses motion.
        const st = this.state;
        const dv = new DataView(data.buffer, data.byteOffset, data.byteLength);
        const m = data[0];
        const accept = (): void => {
            this.expectedSeq = (this.expectedSeq + 1) & 0xff;
            this._markAck();
        };
        const refuse = (code: Nack, text = ""): void => {
            this._flushAck(); // ACKs earned before a rewind land first
            this._nack(code, text);
        };
        if (m === MAGIC_JOB_HDR) {
            if (st !== MachineState.IDLE) return refuse(Nack.BAD_STATE, Object.keys(MachineState).find((k) => MachineState[k as keyof typeof MachineState] === st) ?? "");
            this.state = MachineState.JOB;
            this.context = MachineContext.JOB;
            this.job = JobReason.PREFLIGHT;
            this.timeCredit = 0;
            this.preCount = data[15]!;
            this.jobId = dv.getUint32(3, true);
            this.lostWhy = null;
            this.reattachHeld = false;
            this.toolWant = null;
            this.preIds = [];
            this.heldLayer = null;
            this.layerOpen = false;
            this.curLayer = NO_LAYER;
            this.nextRecord = 0;
            return accept();
        }
        if (st === MachineState.JOB && this.job === JobReason.PREFLIGHT) {
            // Any preflight refusal ends the session.
            const end = (code: Nack, text: string): void => {
                this.state = MachineState.IDLE;
                this.context = MachineContext.IDLE;
                refuse(code, text);
            };
            if (m !== MAGIC_TOOL_HDR) return end(Nack.ORDER, m === MAGIC_LAYER_HDR ? "layer header in preflight" : "record in preflight");
            if (this.preIds.includes(data[1]!)) return end(Nack.TOOL_LIST, `tool ${data[1]} twice`);
            const refused = this.refuseTool;
            if (refused && refused.tool === data[1]) return end(refused.code, refused.text ?? "");
            this.preIds.push(data[1]!);
            if (this.preIds.length === this.preCount) {
                this.job = this.skipPlace ? JobReason.BUFFERING : JobReason.PLACE;
                this.placeSet = false;
            }
            return accept();
        }
        if (this.context === MachineContext.JOB && this.job === JobReason.PLACE) {
            return refuse(Nack.ORDER, m === MAGIC_LAYER_HDR ? "layer header in place" : "no layer open");
        }
        const stopped = st === MachineState.JOB &&
            (this.job === JobReason.TOOL_CHANGE || this.job === JobReason.TOOL_WAIT);
        if (stopped) {
            // Only a layer header in TOOL_WAIT, with the change's tool ready,
            // leaves: to PAUSED, where it must name the resume point.
            const w = this.toolWant;
            const ready = !!w && this.mounted.get(w.head) === w.tool && this.zeroed.has(w.head);
            // The first one after a reattach is the new session asking why it holds.
            if (m === MAGIC_LAYER_HDR && this.job === JobReason.TOOL_WAIT && this.reattachHeld) {
                this.reattachHeld = false;
                return refuse(Nack.TOOL_CHANGE, ready ? "ready, Resume" : w ? this._notReady(w) : "");
            }
            if (m !== MAGIC_LAYER_HDR || this.job !== JobReason.TOOL_WAIT || !ready) {
                return refuse(Nack.TOOL_CHANGE, w ? this._notReady(w) : "");
            }
            this.job = JobReason.PAUSED;
        } else if (this.checkTools && st === MachineState.JOB) {
            if (this.job === JobReason.PAUSED) this.heldLayer = null;
            const resuming = m === MAGIC_LAYER_HDR && !this.heldLayer && this.job === JobReason.PAUSED;
            // The tool and head this frame asks for: its own, or a resume's current ones.
            const want = m === MAGIC_TOOL_HDR && this.heldLayer ? { head: data[3]!, tool: data[1]! }
                : resuming ? { head: this.curHead, tool: this.curTool } : null;
            const ready = want !== null && this.mounted.get(want.head) === want.tool && this.zeroed.has(want.head);
            if (want && !ready) {
                // The job resumes from the held layer's first record, or where it paused.
                if (this.heldLayer) this.resumeAt = { ...this.heldLayer };
                this.heldLayer = null;
                this.toolWant = want;
                this.job = JobReason.TOOL_CHANGE;
                this.toolHead = want.head;
                this.toolChangeAt = Date.now();
                this.motion = [];
                return refuse(Nack.TOOL_CHANGE, this._notReady(want));
            }
        }
        if (st === MachineState.JOB && this.job === JobReason.PAUSED) this.heldLayer = null;
        if (st === MachineState.JOB && this.job === JobReason.PAUSED) {
            const at = this.resumeAt;
            if (m !== MAGIC_LAYER_HDR) return refuse(Nack.PAUSED);
            if (!at || dv.getUint16(3, true) !== at.layer || dv.getUint32(5, true) !== at.record) return refuse(Nack.NO_RESUME);
            this.job = JobReason.BUFFERING;
            this.resumeAt = null;
            this.curLayer = at.layer;
            this.nextRecord = at.record;
            if (this.toolWant) {
                this.curHead = this.toolWant.head;
                this.curTool = this.toolWant.tool;
                this.toolWant = null;
            }
            this.layerOpen = true;
            return accept();
        }
        if (st === MachineState.IDLE) {
            return refuse(Nack.ORDER, m === MAGIC_LAYER_HDR ? "layer header outside a job"
                : m === MAGIC_TOOL_HDR ? "tool header outside a job" : "record outside a job");
        }
        const jobOpen = st === MachineState.JOB &&
            (this.job === JobReason.BUFFERING || this.job === JobReason.RUNNING);
        if (!jobOpen) return refuse(Nack.BAD_STATE, "job is stopping");
        if (m === MAGIC_LAYER_HDR) {
            if (this.heldLayer) return refuse(Nack.ORDER, "layer header with one held");
            this.heldLayer = { layer: dv.getUint16(3, true), record: dv.getUint32(5, true) };
            return accept();
        }
        if (m === MAGIC_TOOL_HDR) {
            if (!this.heldLayer) return refuse(Nack.ORDER, "tool header with no layer held");
            if (!this.preIds.includes(data[1]!)) return refuse(Nack.TOOL_LIST, `tool ${data[1]} not declared`);
            this.curLayer = this.heldLayer.layer;
            this.nextRecord = this.heldLayer.record;
            this.curHead = data[3]!;
            this.curTool = data[1]!;
            this.heldLayer = null;
            this.layerOpen = true;
            return accept();
        }
        if (this.heldLayer) return refuse(Nack.ORDER, "record before its tool header");
        if (!this.layerOpen) return refuse(Nack.ORDER, "no layer open");
        if (this.motion.length >= this.ringSize) {
            this._flushAck();
            return this._nack(Nack.FULL); // backpressure — sender retries
        }
        this.motion.push({
            x: dv.getFloat32(3 + 4 * 6, true), y: dv.getFloat32(3 + 4 * 7, true),
            layer: this.curLayer, record: this.nextRecord++,
        });
        this.lastRecordMs = Date.now();
        this.expectedSeq = (this.expectedSeq + 1) & 0xff;
        this._markAck();
    }

    /** STATUS_RSP byte 5: the current state's reason. */
    /**
     * machineMoving(): a step or sequence live, what admission answers
     * `err busy` for. Legs, jogs and gotos; a job's ring unless paused; a
     * tool change's sequence. Between legs and in a paused job, not busy.
     */
    private _busy(): boolean {
        if (this.homing !== null || this.state === MachineState.JOGGING) return true;
        if (this.state !== MachineState.JOB || this.job === JobReason.PAUSED) return false;
        if (this.job === JobReason.TOOL_CHANGE) return true;
        return this.motion.length > 0 || this.job === JobReason.RUNNING ||
            this.job === JobReason.HOLDING || this.job === JobReason.ABORTING ||
            this.job === JobReason.DWELL;
    }

    /** placePlaced(): `place set` stands in JOB.PLACE. */
    private _placed(): boolean {
        return this.context === MachineContext.JOB && this.job === JobReason.PLACE && this.placeSet;
    }

    private _reason(): number {
        if (this.state === MachineState.JOB) return this.job;
        if (this.state === MachineState.JOGGING) {
            return this.jogQueue.length > 0 ? JOGGING_STEP : JOGGING_CONT;
        }
        return 0;
    }

    // ── the executor ───────────────────────────────────────────────────────────
    // BUFFERING ends as follower.cpp's does: enough queued, a full ring, or
    // nothing new for bufferIdleMs. RUNNING spends banked time a record at a
    // time; a dry ring buffers again, the job staying open until cancel.

    private _tick(): void {
        this._tickHoming();
        const frameS = this.frameMs / 1000;
        this._tickCjog(frameS);
        this._tickJog(frameS);
        if (this.state !== MachineState.JOB) return;
        if (this.job === JobReason.TOOL_CHANGE && Date.now() - this.toolChangeAt >= this.toolChangeMs) {
            this.job = JobReason.TOOL_WAIT;
            // The stop unmounts the head about to cut.
            this.mounted.delete(this.toolHead);
            this.zeroed.delete(this.toolHead);
        }
        if (this.job === JobReason.BUFFERING) {
            const n = this.motion.length;
            if (n === 0) return;
            if (n * this.recordMs < this.bufferMs && n < this.ringSize &&
                Date.now() - this.lastRecordMs < this.bufferIdleMs) return;
            this.job = JobReason.RUNNING;
            this.timeCredit = 0;
        }
        if (this.job !== JobReason.RUNNING) return;
        this.timeCredit += this.frameMs;
        while (this.motion.length > 0 && this.timeCredit >= this.recordMs) {
            const { x, y } = this.motion.shift()!;
            this.timeCredit -= this.recordMs;
            this.pos[0] = Math.round(x * this.jogSpm[0]!);
            this.pos[1] = Math.round(y * this.jogSpm[1]!);
        }
        if (this.motion.length === 0) {
            this.job = JobReason.BUFFERING;
            this.timeCredit = 0;
        }
    }

    // ── control plane handler (called for a parsed text line) ───────────────────
    private _handle(line: string): string {
        const parts = line.split(/\s+/);
        const cmd = parts[0]!;
        const args = parts.slice(1);
        // `S` is a short alias for `this`; the handler has no nested callbacks
        // that would lose `this`, so it is stylistic, not a binding hazard.
        // eslint-disable-next-line @typescript-eslint/no-this-alias
        const S = this;
        const jobPaused = (): boolean => S.state === MachineState.JOB && S.job === JobReason.PAUSED;
        if (S._hostLost() && !HOST_LOST_ALLOWS.has(cmd)) return "err host_lost";
        const isIdlePausedAlarm = (s: MachineState): boolean =>
            s === MachineState.IDLE || s === MachineState.ALARM || jobPaused();

        switch (cmd) {
            case "ping":
                return "pong";
            case "seqreset":
                S.expectedSeq = 0;
                S.pendingAcks = 0; // a deferred ACK names the old numbering
                return "seq reset";
            case "pingnode": {
                // `all` (or no arg) answers on ONE line, not one per node — text
                // plane is one line per command. The scan is the whole bus
                // (1..BUS_ADDR_MAX), not just the axes: it is the bring-up verb
                // that surfaces peripherals too.
                if (!isIdlePausedAlarm(S.state)) return "err bad_state";
                if (args.length === 0 || args[0] === "all") {
                    let out = "nodes";
                    for (let n = 1; n <= BUS_ADDR_MAX; n++) {
                        out += ` ${n}=${S.busNodes.has(n) ? "ok" : "timeout"}`;
                    }
                    return out;
                }
                const node = parseInt(args[0]!, 10);
                if (!(node >= 1 && node <= BUS_ADDR_MAX)) return "err bad_node";
                return `node ${node} ${S.busNodes.has(node) ? "ok" : "timeout"}`;
            }
            case "nodepos": {
                // The node's OWN counter. The sim has no per-node counter
                // distinct from machinePos, so it reports the slot's position —
                // which is the no-lost-steps case, the only one a sim can model.
                if (!isIdlePausedAlarm(S.state)) return "err bad_state";
                const node = parseInt(args[0] ?? "", 10);
                if (!(node >= 1 && node <= BUS_ADDR_MAX)) return "err usage";
                if (!S.busNodes.has(node)) return `node ${node} timeout`;
                const slot = S._nodeSlot(node);
                return `node ${node} pos ${slot === null ? 0 : S.pos[slot]}`;
            }
            // `axes_map` checks each id against the config's axis nodes and
            // `slot_map` doesn't; the sim has no config, so both bind the same.
            case "slot_map":
            case "axes_map": {
                // Bare reads the map: it is absent from STATUS_RSP.
                if (args.length === 0) {
                    return `${cmd} ` + S.slotNode.map((n) => (n === null ? "-" : String(n))).join(" ");
                }
                // Rebinding mid-job would corrupt in-flight motion (§6.2).
                if (!isIdlePausedAlarm(S.state)) return "err bad_state";

                const desired: (number | null)[] = [];
                for (let i = 0; i < MOTION_SLOTS; i++) {
                    const tok = args[i];
                    if (tok === undefined || tok === "") return "err usage";
                    if (tok === "-") { desired.push(null); continue; }
                    const v = parseInt(tok, 10);
                    if (Number.isNaN(v)) return "err usage";
                    if (v === 0) { desired.push(null); continue; }
                    if (v > BUS_ADDR_MAX) return "err bad_node";
                    desired.push(v);
                }
                for (let i = 0; i < MOTION_SLOTS; i++) {
                    for (let j = i + 1; j < MOTION_SLOTS; j++) {
                        if (desired[i] !== null && desired[i] === desired[j]) return "err dup";
                    }
                }

                // Deliberately NOT a diff: disengage everything previously
                // bound, then engage every desired node unconditionally, so a
                // node that silently lost its slot is always re-bound. A node
                // that does not ACK leaves the map untouched — a retry redoes
                // all of it (idempotent, no rollback needed).
                for (const id of desired) {
                    if (id !== null && !S.busNodes.has(id)) return `err node ${id} timeout`;
                }
                S.slotNode = desired;
                // Each incoming node brings its own datum with it, and a slot
                // that lost its node loses the bit. This is the whole point of
                // holding the datum against the node: swapping heads does not
                // mean re-homing, and swapping BACK does not mean re-homing
                // either.
                S._rederiveHomed();
                // Same for the latch: an incoming node standing on its switch
                // brings that with it, and gates the machine again.
                S._rederiveLatched();
                return "ok";
            }
            // `leg seek|retract <node> <dir> <startUs> <floorUs> <rampSteps> <maxSteps>`
            // `leg park <node> <target> <startUs> <floorUs> <rampSteps>`
            // `leg sweep <node> …`
            // — arms ONE leg and returns; the machine sits in HOMING until
            // _tickHoming() finishes it. The numbers are accepted and ignored:
            // this models the protocol, not the motion. seek/retract is not
            // ignored — it is the intent the real node checks before arming
            // (include/common.h, CMD_HOME_LEG).
            //
            // Addresses a BUS ID, like the firmware. No `err unconfigured` and no
            // map lookup: a leg needs no committed axis_map, which is the point
            // of node addressing. Nothing here needs the slot either —
            // _tickHoming() writes the node-framed masks and re-derives the
            // per-slot views, so an unbound node models correctly with no
            // special case.
            case "leg": {
                if (S.homing !== null) return "err busy";
                if (!isIdlePausedAlarm(S.state)) return "err bad_state";
                const verb = args[0];
                const node = parseInt(args[1] ?? "", 10);
                if (!Number.isInteger(node)) return "err usage";
                // No probe session is modelled.
                if (verb === "probe") return "err not_probing";
                // This sim models no index node: no Hall capture, no `index`,
                // no `steprev`. Answering the way a real Pico answers a
                // wrong-kind verb is honest; pretending to sweep would let a
                // test pass against a rotary path that was never exercised.
                if (verb === "sweep") return `err kind_mismatch node ${node} is 1 want 2`;
                if (verb === "park") {
                    if (!S.nodeHomed.has(node)) return "err not_homed";
                    // A park starts clear of its switch.
                    if (S.nodeLatched.has(node)) return `err node ${node} nak intent_mismatch`;
                    S.homing = { node, retract: false, park: true, until: Date.now() + S.homingLegMs };
                    S.state = MachineState.HOMING;
                    return "ok";
                }
                if (verb !== "seek" && verb !== "retract") return "err usage";
                // The node reads its own switch ONCE, here, and that read alone
                // decides seek vs retract. The verb is checked AGAINST it,
                // mirroring the real node's CMD_HOME_LEG handler.
                const retract = S.nodeLatched.has(node);
                if ((verb === "retract") !== retract) return `err node ${node} nak intent_mismatch`;
                S.homing = { node, retract, park: false, until: Date.now() + S.homingLegMs };
                S.state = MachineState.HOMING;
                return "ok";
            }
            // `leg_abort <node>`: stops the supervised leg as a failure; any
            // other node just acks.
            case "leg_abort": {
                const node = parseInt(args[0] ?? "", 10);
                if (!Number.isInteger(node)) return "err usage";
                if (S.homing !== null && S.homing.node === node) {
                    S.homing = null;
                    S.nodeHomed.delete(node);
                    S._rederiveHomed();
                    S.state = MachineState.ALARM;
                    S.faults |= Fault.HOMING;
                }
                return "ok";
            }
            // Keys the Sim does not model answer `!`, as older firmware would.
            case "get": {
                const keys = args.filter((k) => k !== "");
                if (keys.length === 0) return "keys " + SIM_GET_KEYS.join(" ");
                if (keys.length > 32) return "err too_many_keys";
                return keys.map((k) => `${k}=${S._getKey(k) ?? "!"}`).join(" ");
            }
            case "setprobe": {
                if (S.state !== MachineState.IDLE && !jobPaused()) return "err bad_state";
                const z = parseInt(args[0] ?? "", 10);
                if (!Number.isFinite(z)) return "err usage";
                const n = S.slotNode[2];
                if (n === null || n === undefined) return "err unbound";
                if (!S.nodeHomed.has(n)) return "err not_homed";
                S.nodeProbe.set(n, z);
                return `ok probe node=${n} z=${z}`;
            }
            case "unprobe": {
                let n: number | null | undefined = S.slotNode[2];
                if (args[0] !== undefined) {
                    n = parseInt(args[0], 10);
                    if (!(n >= 1 && n <= BUS_ADDR_MAX)) return "err bad_node";
                } else if (n === null || n === undefined) {
                    return "err unbound";
                }
                S.nodeProbe.delete(n);
                return `ok unprobe node=${n}`;
            }
            case "jog":
                return S._jog(args);
            // The soft reset: `ok`, then the boot banner, as the firmware
            // prints it. The sim keeps its state; only the lines are modelled.
            case "reset":
            case "rst":
                if (S.context !== MachineContext.IDLE) return "err bad_state";
                return ["ok", "RS485 controller (115200 baud)", "ready"].join("\n");
            case "stop": // always available; de-energises
                S.state = MachineState.ALARM;
                S.context = MachineContext.IDLE;
                S.faults |= Fault.ESTOP;
                // An estop de-energises everything, so every node loses its
                // datum — not just the four currently bound.
                S.nodeHomed.clear();
                S._rederiveHomed();
                S.homing = null;          // an estop abandons a home in flight
                S.axesEnabled = 0;
                S.nodeEnabled.clear();
                S.motion = [];
                S.jogQueue = [];
                return "ok";
            // enable/disable are TYPE-BLIND relays (§9): they go to any bus id,
            // and the axis bookkeeping applies only when that id is in the axis
            // map. The bit index is the id's SLOT, never `id - 1` — an axis node
            // can be any bus address now.
            // axes_enable targets the MAP — bound slots only, never peripherals.
            case "axes_enable":
                if (isIdlePausedAlarm(S.state)) {
                    if (args.length === 0) return "err usage";
                    // Nothing bound means nothing to enable (cmd/axis.cpp).
                    if (S.slotNode.every((n) => n === null)) return "err unbound";
                    const on = args[0] === "1" || args[0]!.toLowerCase() === "on";
                    for (let i = 0; i < MOTION_SLOTS; i++) {
                        if (S.slotNode[i] === null) continue;
                        if (on) {
                            S.axesEnabled |= 1 << i;
                            S.nodeEnabled.add(S.slotNode[i]!);
                        } else {
                            S.axesEnabled &= ~(1 << i);
                            S.nodeEnabled.delete(S.slotNode[i]!);
                            // De-energise -> datum lost, and lost for the NODE:
                            // the motor may have been back-driven while off, so
                            // re-binding it elsewhere must not resurrect it.
                            S.nodeHomed.delete(S.slotNode[i]!);
                        }
                    }
                    S._rederiveHomed();
                    return "ok";
                }
                return "err bad_state";
            case "enable":
                if (isIdlePausedAlarm(S.state)) {
                    const node = parseInt(args[0] ?? "", 10);
                    if (!(node >= 1 && node <= BUS_ADDR_MAX)) return "err bad_node";
                    const slot = S._nodeSlot(node);
                    if (slot !== null) S.axesEnabled |= 1 << slot;
                    S.nodeEnabled.add(node);
                    return "ok";
                }
                return "err bad_state";
            case "disable":
                if (isIdlePausedAlarm(S.state)) {
                    const node = parseInt(args[0] ?? "", 10);
                    if (!(node >= 1 && node <= BUS_ADDR_MAX)) return "err bad_node";
                    const slot = S._nodeSlot(node);
                    if (slot !== null) S.axesEnabled &= ~(1 << slot);
                    S.nodeEnabled.delete(node);
                    // Per NODE, and unconditionally: de-energising a motor
                    // costs its datum whether or not it currently holds a slot.
                    S.nodeHomed.delete(node);
                    S._rederiveHomed();
                    return "ok";
                }
                return "err bad_state";
            case "setorigin": {
                if (!isIdlePausedAlarm(S.state)) return "err bad_state";
                const axes = args[0] ?? "xyza";
                const m = axisMask(axes);
                for (let i = 0; i < 4; i++) {
                    if (!(m & (1 << i))) continue;
                    // Recorded against the NODE in the slot, not the slot — an
                    // unbound slot has nothing to datum and is skipped, which is
                    // also why the firmware answers `err unbound` when NOTHING
                    // in the mask resolved.
                    const n = S.slotNode[i];
                    if (n === null || n === undefined) continue;
                    S.nodeHomed.add(n);
                    S.nodeProbe.delete(n);
                    S.pos[i] = 0;
                }
                S._rederiveHomed();
                // setorigin recovers from an ESTOP-alarm.
                if (S.state === MachineState.ALARM) {
                    S.state = MachineState.IDLE;
                    S.faults = 0;
                }
                return "ok";
            }
            case "pause":
                return S._pause() ? "ok" : "err bad_state";
            case "mount": {
                const toolWait = S.state === MachineState.JOB && S.job === JobReason.TOOL_WAIT;
                if (!S.checkTools || !(S.state === MachineState.IDLE || toolWait)) return "err bad_state";
                const head = parseInt(args[0] ?? "", 10), tool = parseInt(args[1] ?? "", 10);
                if (!(head >= 0) || !(tool >= 1)) return "err usage";
                if (S.mounted.has(head)) return "err mounted";
                S.zeroed.delete(head);   // a new tool needs a new zero
                S.mounted.set(head, tool);
                return "ok";
            }
            case "unmount": {
                const toolWait = S.state === MachineState.JOB && S.job === JobReason.TOOL_WAIT;
                if (!S.checkTools || !(S.state === MachineState.IDLE || toolWait)) return "err bad_state";
                const head = parseInt(args[0] ?? "", 10);
                if (!(head >= 0)) return "err usage";
                S.mounted.delete(head);
                S.zeroed.delete(head);
                return "ok";
            }
            // Only a stop's selection is modelled: `wzero z` follows it.
            case "select": {
                const toolWait = S.state === MachineState.JOB && S.job === JobReason.TOOL_WAIT;
                if (!S.checkTools || !toolWait) return "err bad_state";
                const head = parseInt(args[0] ?? "", 10);
                if (!(head >= 0)) return "err usage";
                S.toolHead = head;
                return "ok";
            }
            case "wzero": {
                if (!S.checkTools) return "err bad_state";
                const toolWait = S.state === MachineState.JOB && S.job === JobReason.TOOL_WAIT;
                if (!(S.state === MachineState.IDLE || toolWait)) return "err bad_state";
                // XY is held for the whole job.
                if (toolWait && args[0] !== "z" && args[0] !== "z_switch") return "err bad_state";
                const head = toolWait ? S.toolHead : 0;
                if ((args[0] ?? "xyz").includes("z")) {
                    if (S.zeroed.has(head)) return "err zero_already_set z";
                    S.zeroed.add(head);
                }
                return "ok";
            }
            // Only Z is modelled: `wclear z` (or bare) unsets the stop's head.
            case "wclear": {
                if (!S.checkTools) return "err bad_state";
                const toolWait = S.state === MachineState.JOB && S.job === JobReason.TOOL_WAIT;
                if (!(S.state === MachineState.IDLE || toolWait)) return "err bad_state";
                // XY is held for the whole job.
                if (toolWait && (args.length === 0 || args.some((a) => a !== "z"))) return "err bad_state";
                if (args.length === 0 || args.includes("z")) S.zeroed.delete(toolWait ? S.toolHead : 0);
                return "ok";
            }
            // The dot and the work offset are not modelled, so a `go` or `frame` is at rest at once.
            case "place": {
                const go = args[0] === "go";
                const known = go
                    ? args.length === 3 && (args[1] === "xmin" || args[1] === "xmax") &&
                      (args[2] === "ymin" || args[2] === "ymax")
                    : args.length === 1 && ["set", "reset", "frame", "ok"].includes(args[0]!);
                if (!known) return "err usage";
                if (S.context !== MachineContext.JOB || S.job !== JobReason.PLACE) return "err bad_state";
                if (S.state !== MachineState.JOB) return "err busy";
                if ((args[0] === "set") === S.placeSet) return "err bad_state";
                if (args[0] === "set") S.placeSet = true;
                else if (args[0] === "reset") S.placeSet = false;
                else if (args[0] === "ok") S.job = JobReason.BUFFERING;
                return "ok";
            }
            case "cancel":
                if (S.state === MachineState.JOB &&
                    (S.job === JobReason.PAUSED || S.job === JobReason.BUFFERING ||
                     S.job === JobReason.TOOL_WAIT || S.job === JobReason.PREFLIGHT ||
                     S.job === JobReason.PLACE)) {
                    S.state = MachineState.IDLE;
                    S.context = MachineContext.IDLE;
                    S.motion = [];
                    return "ok";
                }
                return "err bad_state";
            case "unalarm":
                if (S.state === MachineState.ALARM) {
                    if (S.faults & Fault.ESTOP) return "err estop";
                    // A latched limit is not cleared by asking: `unalarm` moves
                    // nothing, so LATCHED stays and so does ALARM — a retract
                    // is the way out.
                    S.faults = S.axesLatched !== 0 ? Fault.LATCHED : 0;
                    if (S.faults === 0) S.state = MachineState.IDLE;
                    return `ok faults=0x${S.faults.toString(16).padStart(4, "0")}`;
                }
                return "err bad_state";
            // ── peripheral relays (knife / vacuum) ───────────────────────────
            // Deliberately NOT state-gated: the firmware's gates on these five
            // verbs are commented out so the operator can work the oscillator,
            // blower and vacuum DURING a cut (control_plane.cpp). A sim that
            // still refused them during a job would make the demo look broken
            // in exactly the case the change was made for.
            //
            // Replies follow the relay convention — `node <id> ok`, not `ok` —
            // because the answer is about a bus node, not the Pico.
            case "knife_osc": {
                const node = parseInt(args[0] ?? "", 10);
                if (!(node >= 1 && node <= BUS_ADDR_MAX) || args[1] === undefined) return "err usage";
                if (!S.busNodes.has(node)) return `node ${node} timeout`;
                S.knifeOsc.set(node, args[1] === "on" || args[1] === "1");
                return `node ${node} ok`;
            }
            case "knife_blower": {
                const node = parseInt(args[0] ?? "", 10);
                const duty = parseInt(args[1] ?? "", 10);
                if (!(node >= 1 && node <= BUS_ADDR_MAX) || !(duty >= 0 && duty <= 100)) return "err usage";
                if (!S.busNodes.has(node)) return `node ${node} timeout`;
                S.knifeBlower.set(node, duty);
                return `node ${node} ok`;
            }
            case "vac_pump": {
                const node = parseInt(args[0] ?? "", 10);
                if (!(node >= 1 && node <= BUS_ADDR_MAX) || args[1] === undefined) return "err usage";
                if (!S.busNodes.has(node)) return `node ${node} timeout`;
                S.vacPump.set(node, args[1] === "on" || args[1] === "1");
                return `node ${node} ok`;
            }
            case "vac_servo": {
                const node = parseInt(args[0] ?? "", 10);
                const idx = parseInt(args[1] ?? "", 10);
                if (!(node >= 1 && node <= BUS_ADDR_MAX) || !(idx >= 0 && idx <= 6) || args[2] === undefined) {
                    return "err usage";
                }
                if (!S.busNodes.has(node)) return `node ${node} timeout`;
                S.vacServo.set(`${node}:${idx}`, args[2] === "on" || args[2] === "1");
                return `node ${node} ok`;
            }
            case "vac_switch": {
                const node = parseInt(args[0] ?? "", 10);
                if (!(node >= 1 && node <= BUS_ADDR_MAX)) return "err usage";
                if (!S.busNodes.has(node)) return `node ${node} timeout`;
                // Nothing actuates the switch in a sim — it reads at rest.
                return `node ${node} switch closed (level=0)`;
            }
            default:
                return "err unknown";
        }
    }

    /**
     * Finish a modelled home once its leg time is up.
     *
     * The verdict is decided by which move this was, exactly as on the Pico: a
     * seek ends ON the switch, a retract ends OFF it, and the terminal state
     * follows from the latch mask rather than from the leg — so an axis parked
     * clear lands IDLE while one still holding a switch lands
     * ALARM/LIMIT_LATCHED, whichever leg put it there.
     */
    private _tickHoming(): void {
        const h = this.homing;
        if (h === null || Date.now() < h.until) return;
        this.homing = null;

        // A park ends off its switch with the datum kept: it moved within it.
        if (!h.park) {
            if (h.retract) this.nodeLatched.delete(h.node);
            else this.nodeLatched.add(h.node);
            this._rederiveLatched();

            // A home moves the axis with the NODE's own pulser, which the
            // master does not count, so the datum is dropped either way —
            // §3.4's closing `setorigin` is what re-derives it.
            this.nodeHomed.delete(h.node);
            this._rederiveHomed();
        }

        this.faults = (this.faults & ~Fault.LATCHED) |
            (this.axesLatched !== 0 ? Fault.LATCHED : 0);
        this.state = this.faults !== 0 ? MachineState.ALARM : MachineState.IDLE;
    }

    /** Per-slot view of `nodeLatched`, rebuilt on every bind — as for the datum. */
    _rederiveLatched(): void {
        let m = 0;
        for (let s = 0; s < MOTION_SLOTS; s++) {
            const n = this.slotNode[s];
            if (n !== null && n !== undefined && this.nodeLatched.has(n)) m |= 1 << s;
        }
        this.axesLatched = m;
    }

    /**
     * Rebuild `axesHomed` from `nodeHomed` and the current bindings, the way
     * slotAdoptStatus() does on the Pico. Called after anything that changes
     * either — a rebind, a datum, a de-energise.
     */
    _rederiveHomed(): void {
        let m = 0;
        for (let s = 0; s < MOTION_SLOTS; s++) {
            const n = this.slotNode[s];
            if (n !== null && n !== undefined && this.nodeHomed.has(n)) m |= 1 << s;
        }
        this.axesHomed = m;
    }

    /** One `get` key's value, `-` when it does not apply, undefined if unmodelled. */
    _getKey(key: string): string | undefined {
        const hex = (v: number, w: number) => `0x${v.toString(16).padStart(w, "0")}`;
        switch (key) {
            case "state":     return String(this.state);
            case "enabled":   return hex(this._nodeEnabled(), 3);
            case "homed":     return hex(this._nodeHomedMask(), 3);
            case "faults":    return hex(this.faults, 4);
            case "ctx":       return String(this.context);
            case "job":       return this.context === MachineContext.JOB ? String(this.job) : "-";
            case "host":      return this.context === MachineContext.JOB ? (this._hostLost() ? "0" : "1") : "-";
            case "jobid":     return this.context === MachineContext.JOB ? this.jobId.toString(16).padStart(8, "0") : "-";
            case "resume_layer":  return this._resumeAt()?.layer.toString() ?? "-";
            case "resume_record": return this._resumeAt()?.record.toString() ?? "-";
            case "latched": {
                let m = 0;
                for (const n of this.nodeLatched) m |= 1 << n;
                return hex(m, 3);
            }
            case "probed":    return this._probeZ() === undefined ? "0" : "1";
            case "pz":        return String(this._probeZ() ?? "-");
            case "buf":         return String(this.motion.length);
            case "busy":        return this._busy() ? "1" : "0";
            case "placed":      return this._placed() ? "1" : "0";
            case "pos":         return this._nodePos();
            case "jogging":
                return this.state !== MachineState.JOGGING ? "-"
                    : String(this.jogQueue.length > 0 ? JOGGING_STEP : JOGGING_CONT);
            default:          return undefined;
        }
    }

    /** `<node>:<steps>` per bound node, id order; `-` steps when unhomed. */
    private _nodePos(): string {
        const at: [number, string][] = [];
        for (let s = 0; s < MOTION_SLOTS; s++) {
            const n = this.slotNode[s];
            if (n === null || n === undefined) continue;
            at.push([n, this.nodeHomed.has(n) ? String(this.pos[s]) : "-"]);
        }
        at.sort((a, b) => a[0] - b[0]);
        return at.length ? at.map(([n, v]) => `${n}:${v}`).join(",") : "-";
    }

    private _nodeHomedMask(): number {
        let m = 0;
        for (const n of this.nodeHomed) m |= 1 << n;
        return m;
    }

    private _nodeEnabled(): number {
        let m = 0;
        for (const n of this.nodeEnabled) m |= 1 << n;
        return m;
    }

    /** The probe height held for the Z in slot 2, if any. */
    private _probeZ(): number | undefined {
        const n = this.slotNode[2];
        return n !== null && n !== undefined && this.nodeHomed.has(n)
            ? this.nodeProbe.get(n)
            : undefined;
    }

    /** Which stream slot a bus id is ENGAGE-bound to, or null (nodeSlot()). */
    private _nodeSlot(node: number): number | null {
        const i = this.slotNode.indexOf(node);
        return i < 0 ? null : i;
    }

    /** Test hook: detect a text write (all bytes < 0x80, ASCII-printable). */
    private _isTextLine(data: Uint8Array): boolean {
        for (let i = 0; i < data.length; i++) {
            const b = data[i]!;
            if (b >= 0x80) return false;
        }
        return true;
    }

    /**
     * plannerExecPoint: set exactly while the context is JOB. The executing
     * record is not modelled; the resume point while paused, else the next
     * record expected.
     */
    private _execPoint(): { layer: number; record: number } | null {
        if (this.context !== MachineContext.JOB) return null;
        return this._resumeAt() ?? { layer: this.curLayer, record: this.nextRecord };
    }

    /** The resume point: reported in PAUSED and in a tool change's stages. */
    private _resumeAt(): { layer: number; record: number } | null {
        const held = this.job === JobReason.PAUSED || this.job === JobReason.TOOL_CHANGE || this.job === JobReason.TOOL_WAIT;
        return this.context === MachineContext.JOB && held ? this.resumeAt : null;
    }

    /** Why `want`'s tool isn't ready, as the controller says it on NACK_TOOL_CHANGE. */
    private _notReady(want: { head: number; tool: number }): string {
        if (this.mounted.get(want.head) !== want.tool) return `tool ${want.tool} not on head ${want.head}, mount it`;
        if (!this.zeroed.has(want.head)) return `head ${want.head} z not zeroed, wzero z`;
        return "tool change not done";
    }

    /** Pause a cutting job; false if it isn't cutting. */
    private _pause(): boolean {
        if (this.state !== MachineState.JOB || !this.layerOpen ||
            (this.job !== JobReason.BUFFERING && this.job !== JobReason.RUNNING)) return false;
        // The oldest queued record is the one running; an empty ring resumes at the next.
        const m = this.motion[0];
        this.resumeAt = m ? { layer: m.layer, record: m.record } : { layer: this.curLayer, record: this.nextRecord };
        this.motion = [];
        this.job = JobReason.PAUSED;
        return true;
    }

    private _hostLost(): boolean {
        return this.lostWhy !== null && this.context === MachineContext.JOB;
    }

    /**
     * Test hook: close the job's session as the host watch does, for a port
     * closed (`dtr`) or a host gone quiet (`silence`, only while cutting). A
     * cutting job pauses; one in preflight ends; any other stage is kept.
     */
    _dropHost(why: "dtr" | "silence"): void {
        if (this.context !== MachineContext.JOB || this.lostWhy) return;
        const cutting = this.state === MachineState.JOB &&
            (this.job === JobReason.RUNNING || this.job === JobReason.DWELL ||
             (this.job === JobReason.BUFFERING && this.layerOpen));
        if (why === "silence" && !cutting) return;
        this.lostWhy = why === "dtr" ? "port closed, reattach with JOB_HDR" : "host beat timeout, reattach with JOB_HDR";
        if (this.state === MachineState.JOB && this.job === JobReason.PREFLIGHT) {
            this.state = MachineState.IDLE;
            this.context = MachineContext.IDLE;
            this.lostWhy = null;
            return;
        }
        if (cutting) this._pause();
    }

    /** Test hook: drive the sim into a running job so pause/resume can be exercised. */
    _forceRunning(): void {
        this.state = MachineState.JOB;
        this.context = MachineContext.JOB;
        this.job = JobReason.RUNNING;
        this.layerOpen = true;
    }
}