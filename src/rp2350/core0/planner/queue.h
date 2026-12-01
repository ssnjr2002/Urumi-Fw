#pragma once
#include <stdint.h>

// queue.h — Core 0's side of planner motion: lines and Béziers into the shared
// ring.
//
// Core 1 runs what is queued (core1/emit/follower.cpp). Lines and Béziers are
// jogs, run as STATE_JOGGING; records are a job, run as STATE_JOB, opened by a
// layer. Jogs are accepted in IDLE or while jogs run, records while a job buffers
// or runs; refused while the ring holds the other kind, and once a pause or
// abort is requested.

enum PlannerQueueResult : uint8_t {
    PQ_OK = 0,
    PQ_BAD_STATE,   // not IDLE or motion of this kind, or stopping
    PQ_NO_CONFIG,   // no valid machine config
    PQ_NO_LIMITS,   // maxFeed or maxAccel is 0 on an axis the move needs
    PQ_FULL,        // the ring is full; try again as it drains
    PQ_BAD_CURVE,   // a degenerate handle, a cusp, or an unfittable curve
    PQ_NO_FEED,     // a record before any `feed`
    PQ_SOFT_LIMIT,  // the bed mesh would take Z outside its soft range, or A
                    // would swing a blade's axis from a tip outside XY's
    PQ_NO_JOB,      // a record with no job open (no LAYER_HDR yet)
    PQ_NO_RESUME,   // a LAYER_HDR in JOB.PAUSED not naming where the job stopped
    PQ_NOT_HOMED,   // a tangential or chamber layer with A not homed
};

namespace planner { struct Bezier; }
struct LayerMotion;

// Queue a straight move to (x, y) in machine mm at `feed` mm/s. On an empty,
// idle ring the move starts from machinePos.
// `reason` is the RingOwner it runs as; it joins only a ring of that kind.
// A continuous jog ends where the bed mesh would take Z outside its soft range;
// any other XY move is refused there (PQ_SOFT_LIMIT), as are Béziers and
// records.
PlannerQueueResult plannerQueueLine(float x, float y, float feed, uint8_t reason);

// Queue a move of slot k (SLOT_Z or SLOT_A) by `d` mm or degrees from where the
// queued moves end, at `feed` units/s. PQ_NO_LIMITS when no head binds the slot.
PlannerQueueResult plannerQueueAxis(uint8_t k, float d, float feed, uint8_t reason);

// Queue a cubic Bézier from the end of the last move (machinePos on an empty,
// idle ring) through handles p1, p2 to p3, machine mm, at `feed` mm/s.
PlannerQueueResult plannerQueueBezier(float x1, float y1, float x2, float y2,
                                      float x3, float y3, float feed);

// The machine's cut feed and the travel feed for streamed records, mm/s; held
// until reboot. A layer's own cut feed overrides the machine's.
void plannerSetFeed(float cut, float travel);

// The machine's cut feed: plannerSetFeed's, else the config's cutFallback.
float plannerMachineFeed();

// Whether layer `layer`, from its record `record`, cut at `cut` mm/s could open
// now: PQ_NO_FEED without a cut or travel feed. In JOB.PAUSED, PQ_NO_RESUME
// unless it names where the job stopped (plannerResumePoint); otherwise
// PQ_BAD_CURVE inside a contour, else admit's verdict.
PlannerQueueResult plannerLayerCheck(float cut, uint16_t layer, uint32_t record);

// What the last record refused with PQ_SOFT_LIMIT failed, as NACK text: the
// move and how far out.
const char* plannerSoftLimitWhy();

// `mo`'s travel and cut heights, flat machine Z at the selected head's work Z.
void plannerLayerHeights(const LayerMotion& mo, float* up, float* down);

// Start the layer (checked as plannerLayerCheck on mo.cutFeed), and resume a
// paused job, its first record cut from kResumeMargin before where it stopped.
// Records count from `record`, and run at `mo`'s feeds and heights.
PlannerQueueResult plannerOpenLayer(const LayerMotion& mo, uint16_t layer, uint32_t record);

// Open a job from IDLE in JOB.PREFLIGHT, its ring empty and no layer open.
PlannerQueueResult plannerOpenJob();

// End a job in JOB.PREFLIGHT back to IDLE.
void plannerClosePreflight();

// A layer has opened in this job: until then there is no resume point or
// current tool, so `pause` is refused and records are PQ_NO_JOB.
bool plannerLayerOpened();

// A contour is open: its END has not been queued.
bool plannerInContour();

// Hold the job for a tool change (a layer checked as plannerLayerCheck):
// JOB.TOOL_CHANGE at once from PAUSED or a dry BUFFERING; otherwise
// toolChangePending, and Core 1 lands it when the ring runs dry. *fromPaused: it
// came from PAUSED.
PlannerQueueResult plannerHoldForTool(bool* fromPaused);

// JOB reason `from` to `to` with the ring idle and empty, handing the ring back
// to the job. False if the job is not in `from` or the ring is in use.
bool plannerJobSwap(uint8_t from, uint8_t to);

// Where a held job resumes: the layer and record a LAYER_HDR must name.
// False unless JOB.PAUSED, TOOL_CHANGE or TOOL_WAIT.
bool plannerResumePoint(uint16_t* layer, uint32_t* record);

// A new layer's tool change has begun: it resumes at `layer`, `record`, from
// the curve's start. Only in JOB.TOOL_CHANGE.
void plannerToolResume(uint16_t layer, uint32_t record);

// Where a job is: the record its running block belongs to (an inserted block
// carries the record it leads into), the resume point while paused or in a tool
// change, the oldest queued or next expected record before a block runs. False with no job.
// `ctx` gets machineContext, read under the same lock.
bool plannerExecPoint(uint16_t* layer, uint32_t* record, uint8_t* ctx);

// Queue a host-analysed record (checkBezier fills the rest of `b`). Contour
// framing: `start` opens a contour: Z to zClearance over work Z, travel to p0,
// plunge to the layer's depth; any other record must continue the ring's end;
// `end` closes the contour and lifts back to zClearance. The first record after
// a LAYER_HDR is a START whatever its flags. PQ_BAD_CURVE for a failed check or
// broken framing; PQ_SOFT_LIMIT for a height outside Z's soft range, or a
// swivel no heading equivalent inside the tool's aMaxDeg reaches. A tangential
// tool swivels A to the curve's heading after a START's travel and at a `brk`
// (BREAK), lifting for a turn past cornerAngleDeg; A holds between.
// `breakDist` is the record's nextBreakDist, tagged on its blocks. A swivel
// picks the equivalent that centres `sweepMin`..`sweepMax` (degrees from p0's
// heading to the next BREAK or END) in the cable; for a sweep wider than the
// cable, the one fitting the record that leaves the most room. A smooth join
// whose record does not fit from the current A lifts and unwinds there.
PlannerQueueResult plannerQueueRecord(planner::Bezier& b, bool start, bool brk, bool end,
                                      uint16_t breakDist, int16_t sweepMin, int16_t sweepMax);

// A job at rest with its ring empty (held by a pause, or aborted): queue a lift
// to zClearance over work Z and, with the tool on, a TOOL_EV_OFF after it, run
// as JOB reason `why` (JOB_HOLDING or JOB_ABORTING). No lift when Z is already
// there or it cannot run (no config, Z limits or room in Z's soft range). False
// when nothing was queued.
bool plannerQueueLift(uint8_t why);

// FACT_DUTY_HELD: queue lift, tool off, tool on and plunge at dutyStop ahead of
// the ring, replan, and release Core 1 (dutyWait). F_TOOL if the lift and
// plunge do not fit Z's soft range or the ring; the fault aborts the job.
void plannerDutyLift();

// A held job at rest, its ring empty: land JOB.PAUSED. False otherwise.
bool plannerLandPaused();

// Forget an open contour: seqreset, abort, soft reset.
void plannerEndContour();

// Where the next jog starts on slots X, Y, Z, A, machine units (A in degrees,
// turns included): the ring's end, or machinePos on an empty, idle ring. False
// while another kind (RingOwner) owns the ring.
bool plannerJogFrom(float at[4], uint8_t reason);

// Stop the jogs in the ring: brake and discard if Core 1 runs them, else empty
// the ring.
void plannerStopJog();

// Blocks queued, the running one included.
int plannerQueueDepth();
