/**
 * The fault mask, the levels and the state they publish
 * (src/rp2350/core0/ops/machine.cpp) against faked owners.
 */

#include "doctest.h"
#include <string.h>

#include "../../src/rp2350/core0/ops/machine.cpp"

// ── fakes ───────────────────────────────────────────────────────────────────

volatile uint8_t  machineState;
volatile uint8_t  machineContext;
volatile uint8_t  ringOwner;
volatile uint8_t  jobReason;
volatile bool     estopRequested, estopSwept, abortRequested, plannerActive;
planner::Planner  plannerRing;
spin_lock_t       lockStorage;
spin_lock_t*      plannerLock = &lockStorage;
uint8_t           homingLatched;
volatile uint32_t dutyEpoch;

namespace {
bool degraded, blocking, complete = true;
bool legsLive, probeLeg;
uint8_t seqId;                              // the live sequence, SEQ_NONE for none
bool    seqWaits;
int  dropped, aborted, probeDowns, jogStops, seqAborts;
bool probeRestored;

void reset() {
    degraded = blocking = legsLive = probeLeg = probeRestored = false;
    complete = true;
    dropped = aborted = probeDowns = jogStops = seqAborts = 0;
    seqId = SEQ_NONE;
    seqWaits = false;
    jobReason = JOB_BUFFERING;
    homingLatched = 0;
    abortRequested = plannerActive = false;
    plannerRing.reset({0, 0});
    machineReset();
    machinePublish();
}
}  // namespace

bool busDegraded(void)        { return degraded; }
void nodeflashClose(bool)     {}
bool machineCfgBlocking()     { return blocking; }
bool slotMapComplete(void)    { return complete; }
bool runnerLive(void)         { return legsLive; }
uint8_t runnerDropAll(LegEnd*)  { dropped++; legsLive = false; return 0; }
uint8_t runnerAbortAll(LegEnd*) { aborted++; legsLive = false; return 0; }
bool probeLegInFlight(void)   { return probeLeg; }
void probeTeardown(bool restore) {
    probeDowns++;
    probeRestored = restore;
    probeLeg = false;
    contextClose(CTX_PROBE);
}
void plannerStopJog() { jogStops++; }
bool plannerQueueLift(uint8_t) { return false; }   // nothing to lift: the abort lands at once
bool    sequenceLive(void)    { return seqId != SEQ_NONE; }
uint8_t sequenceId(void)      { return seqId; }
bool    sequenceWaiting(void) { return seqId != SEQ_NONE && seqWaits; }
// The step is cut before the sequence goes.
void    sequenceAbort(void) {
    if (seqId == SEQ_NONE) return;
    CHECK(!legsLive);
    seqAborts++;
    seqId = SEQ_NONE;
    seqWaits = false;
}

// ── tests ───────────────────────────────────────────────────────────────────

TEST_CASE("each held bit follows its condition and publishes ALARM") {
    reset();
    CHECK(machineFaults() == 0);
    degraded = true;      CHECK(machineFaults() == F_BUS);
    blocking = true;      CHECK(machineFaults() == (F_BUS | F_CONFIG));
    complete = false;     CHECK(machineFaults() == (F_BUS | F_CONFIG | F_UNMAPPED));
    homingLatched = 0x04; CHECK(machineFaults() == F_HELD);
    machinePublish();
    CHECK(machineState == STATE_ALARM);
    degraded = blocking = false;
    complete = true;
    homingLatched = 0;
    machinePublish();
    CHECK(machineState == STATE_IDLE);
}

TEST_CASE("several faults show at once") {
    reset();
    complete = false;
    homingLatched = 0x01;
    faultSet(F_PROBE);
    CHECK(machineFaults() == (F_UNMAPPED | F_LATCHED | F_PROBE));
}

TEST_CASE("an event bit survives its held neighbours clearing") {
    reset();
    homingLatched = 0x01;
    faultSet(F_HOMING);
    CHECK(machineState == STATE_ALARM);
    homingLatched = 0;
    machinePublish();
    CHECK(machineFaults() == F_HOMING);
    CHECK(machineState == STATE_ALARM);
    faultsClearEvents();
    machinePublish();
    CHECK(machineState == STATE_IDLE);
}

TEST_CASE("faultSet takes event bits only") {
    reset();
    faultSet(F_BUS | F_ESTOP | F_FACTS);
    CHECK(machineFaults() == F_FACTS);
}

TEST_CASE("publish from the levels: context, then step, then faults") {
    reset();
    complete = false;                       // a held fault under all of them
    contextOpen(CTX_HOMING);  CHECK(machineState == STATE_HOMING);
    contextClose(CTX_PROBE);  CHECK(machineState == STATE_HOMING);   // not open
    contextClose(CTX_HOMING); CHECK(machineState == STATE_ALARM);
    contextOpen(CTX_PROBE);   CHECK(machineState == STATE_PROBING);
    contextClose(CTX_PROBE);

    contextOpen(CTX_HOMING);
    legsLive = true;
    contextClose(CTX_PROBE);  CHECK(aborted == 0);                   // not open
    contextClose(CTX_HOMING); CHECK(aborted == 1);                   // the step goes first
    CHECK(machineState == STATE_ALARM);

    legsLive = true;
    machinePublish();         CHECK(machineState == STATE_TRAVERSE);
    legsLive = false;

    ringOwner = RING_JOG_STEP;
    plannerActive = true;
    machinePublish();         CHECK(machineState == STATE_JOGGING);
    plannerActive = false;
    machinePublish();         CHECK(machineState == STATE_ALARM);

    complete = true;
    machineContext = CTX_JOB;
    machinePublish();         CHECK(machineState == STATE_JOB);
}

TEST_CASE("the estop: ESTOP until swept, then ALARM until unstop") {
    reset();
    contextOpen(CTX_HOMING);
    legsLive = true;
    estopLatch();
    CHECK(estopRequested);
    CHECK(dropped == 1);                    // dropped, not aborted: Core 1 sweeps
    CHECK(aborted == 0);
    CHECK(machineContext == CTX_IDLE);
    CHECK(machineState == STATE_ESTOP);
    CHECK(machineFaults() == F_ESTOP);
    estopSwept = true;                      // Core 1's sweep is done
    machinePublish();
    CHECK(machineState == STATE_ALARM);
    faultsClearEvents();                    // `unalarm` does not clear it
    CHECK(estopLatched());
    estopClear();
    CHECK(!estopRequested);
    CHECK(!estopSwept);
    CHECK(machineState == STATE_IDLE);
}

TEST_CASE("teardown: step before context; probe restored on a fault only") {
    reset();
    contextOpen(CTX_PROBE);
    probeLeg = true;
    faultSet(F_FACTS);
    CHECK(probeDowns == 1);
    CHECK(probeRestored);
    CHECK(machineState == STATE_ALARM);

    reset();
    contextOpen(CTX_PROBE);
    estopLatch();
    CHECK(probeDowns == 1);
    CHECK(!probeRestored);

    reset();
    legsLive = true;
    faultSet(F_HOMING);
    CHECK(aborted == 1);
    CHECK(machineState == STATE_ALARM);
}

TEST_CASE("a job closes on estop at once, on a fault once Core 1 has aborted") {
    reset();
    machineContext = CTX_JOB;
    estopLatch();
    CHECK(machineContext == CTX_IDLE);

    reset();
    machineContext = CTX_JOB;
    faultSet(F_FACTS);
    CHECK(abortRequested);
    CHECK(machineContext == CTX_JOB);       // still braking
    machinePublish();
    CHECK(machineState == STATE_JOB);
    abortRequested = false;                 // Core 1 dropped the ring
    machinePublish();
    CHECK(machineContext == CTX_IDLE);
    CHECK(machineState == STATE_ALARM);
}

TEST_CASE("a fault stops a jog; an abort with no job opens nothing") {
    reset();
    ringOwner = RING_JOG_CONT;
    plannerActive = true;
    faultSet(F_FACTS);
    CHECK(jogStops == 1);

    reset();
    jobAbort();
    abortRequested = false;
    machinePublish();
    CHECK(machineContext == CTX_IDLE);
    CHECK(machineState == STATE_IDLE);
}

TEST_CASE("a job's abort cuts its sequence; outside a job a sequence runs on") {
    reset();
    machineContext = CTX_JOB;
    seqId = SEQ_PLACE;
    jobAbort();
    CHECK(seqId == SEQ_NONE);
    CHECK(seqAborts == 1);

    reset();
    seqId = SEQ_HOME;
    jobAbort();
    CHECK(seqId == SEQ_HOME);
    CHECK(seqAborts == 0);
    reset();
}

TEST_CASE("admission per kind at rest, in ALARM and in a paused job") {
    reset();
    for (uint8_t k = K_ANY; k <= K_CLEAR; k++) CHECK(machineAdmit(k) == nullptr);

    homingLatched = 0x01;                   // only F_LATCHED: a home may run
    CHECK(machineAdmit(K_SEQUENCE) == nullptr);
    complete = false;                       // any other fault refuses it
    CHECK(strcmp(machineAdmit(K_SEQUENCE), "bad_state") == 0);
    CHECK(machineAdmit(K_WRITE) == nullptr);   // writes are recovery

    reset();
    machineContext = CTX_JOB;
    jobReason = JOB_PAUSED;
    plannerRing.pushLine({10, 0}, 10, {}, 0.05f, {});   // the rest of the job, parked
    CHECK(machineAdmit(K_WRITE) == nullptr);
    CHECK(machineAtRest());
    CHECK(strcmp(machineAdmit(K_STEP), "bad_state") == 0);
    CHECK(strcmp(machineAdmit(K_CLEAR), "bad_state") == 0);
    jobReason = JOB_RUNNING;
    CHECK(strcmp(machineAdmit(K_WRITE), "busy") == 0);
    plannerRing.reset({0, 0});              // buffering, nothing queued
    jobReason = JOB_BUFFERING;
    CHECK(strcmp(machineAdmit(K_WRITE), "bad_state") == 0);
}

TEST_CASE("a live step or sequence refuses as busy") {
    reset();
    legsLive = true;
    CHECK(strcmp(machineAdmit(K_WRITE), "busy") == 0);
    CHECK(strcmp(machineAdmit(K_SEQUENCE), "busy") == 0);
    CHECK(strcmp(machineAdmit(K_STEP), "busy") == 0);   // one raw leg at a time
    CHECK(machineAdmit(K_READ) == nullptr);

    reset();
    seqId = SEQ_HOME;                       // a `home` run between phases
    CHECK(strcmp(machineAdmit(K_STEP), "busy") == 0);
    CHECK(!machineBusFree());
}

TEST_CASE("a sequence publishes by name, over the job context") {
    reset();
    seqId = SEQ_HOME;
    legsLive = true;
    machinePublish();         CHECK(machineState == STATE_HOMING);
    machineContext = CTX_JOB;
    jobReason = JOB_PAUSED;
    machinePublish();         CHECK(machineState == STATE_HOMING);
    seqId = SEQ_RECOVERY;
    machinePublish();         CHECK(machineState == STATE_HOMING);

    reset();
    seqId = SEQ_GOTO;                       // JOGGING over its park legs too
    legsLive = true;
    machinePublish();         CHECK(machineState == STATE_JOGGING);
    CHECK(strcmp(machineAdmit(K_STEP), "busy") == 0);
    legsLive = false;
    machinePublish();         CHECK(machineState == STATE_JOGGING);

    reset();
    seqId = SEQ_TRAVERSE;                   // a traverse is its legs
    legsLive = true;
    machinePublish();         CHECK(machineState == STATE_TRAVERSE);

    reset();
    contextOpen(CTX_HOMING);
    seqId = SEQ_LEG;                        // the manual context keeps its name
    legsLive = true;
    machinePublish();         CHECK(machineState == STATE_HOMING);
}

TEST_CASE("a sequence's wait is the step") {
    reset();
    seqId = SEQ_HOME;
    seqWaits = true;
    CHECK(machineStep() == STEP_WAIT);
    CHECK(strcmp(machineAdmit(K_WRITE), "busy") == 0);
    legsLive = true;
    CHECK(machineStep() == STEP_LEGS);
}

TEST_CASE("teardown and a context close: step, sequence, context") {
    reset();
    seqId = SEQ_HOME;
    legsLive = true;
    faultSet(F_HOMING);
    CHECK(aborted == 1);
    CHECK(seqAborts == 1);

    reset();
    seqId = SEQ_HOME;
    legsLive = true;
    estopLatch();
    CHECK(dropped == 1);
    CHECK(seqAborts == 1);

    reset();
    contextOpen(CTX_HOMING);
    seqId = SEQ_LEG;
    contextClose(CTX_HOMING);
    CHECK(seqAborts == 1);
    CHECK(machineContext == CTX_IDLE);
}

TEST_CASE("a manual context admits only its own rows") {
    reset();
    machineContext = CTX_HOMING;
    CHECK(strcmp(machineAdmit(K_WRITE), "bad_state") == 0);
    CHECK(machineAdmit(K_WRITE | K_IN_HOMING) == nullptr);
    CHECK(strcmp(machineAdmit(K_WRITE | K_IN_PROBE), "bad_state") == 0);
    CHECK(machineAdmit(K_ANY) == nullptr);
    CHECK(machineBusFree());
    CHECK(!machineAtRest());

    machineContext = CTX_PROBE;
    probeLeg = true;
    CHECK(strcmp(machineAdmit(K_WRITE | K_IN_PROBE), "busy") == 0);
    CHECK(strcmp(machineAdmit(K_STEP | K_IN_PROBE), "busy") == 0);
    probeLeg = false;
    CHECK(machineAdmit(K_STEP | K_IN_PROBE) == nullptr);
}

TEST_CASE("the estop: only reads, stop and writes once swept") {
    reset();
    estopLatch();
    CHECK(strcmp(machineAdmit(K_WRITE), "bad_state") == 0);
    CHECK(strcmp(machineAdmit(K_STEP), "bad_state") == 0);
    CHECK(strcmp(machineAdmit(K_CONTEXT), "bad_state") == 0);
    estopSwept = true;
    CHECK(machineAdmit(K_WRITE) == nullptr);
    CHECK(machineAdmit(K_CLEAR) == nullptr);
    CHECK(strcmp(machineAdmit(K_STEP), "bad_state") == 0);
}