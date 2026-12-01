// host_watch.cpp — see host_watch.h.

#include <Arduino.h>
#include "host_watch.h"
#include "../ipc/shared_state.h"
#include "planner/queue.h"

static const char kPortClosed[] = "port closed, reattach with JOB_HDR";
static const char kTimeout[]    = "host beat timeout, reattach with JOB_HDR";

static bool        sampled  = false;
static bool        dtrWas   = false;
static uint32_t    dtrDrops = 0;
static uint32_t    heardMs  = 0;
static bool        armedWas = false;
static uint32_t    armedMs  = 0;
static bool        dtrHeld  = false;   // DTR fell in this job, not reattached
static bool        lost     = false;
static const char* lostWhy  = nullptr; // set once the job is held or latched

// Heard now ends a silence in the same pass, so a `get host` reads the host that
// asked. A DTR loss stands: the speaker is a new session.
void hostWatchHeard(void) {
    heardMs = millis();
    if (!dtrHeld) lost = false;
}

// The reasons a lost host holds: the job has a resume point to come back to.
// BUFFERING before the first layer has none, and nothing to cut.
static bool resumable(uint8_t why) {
    return why == JOB_RUNNING || why == JOB_DWELL || why == JOB_HOLDING ||
           why == JOB_PAUSED || (why == JOB_BUFFERING && plannerLayerOpened());
}

void hostWatchTick(void) {
    const bool dtr = Serial.dtr();
    if (sampled && dtrWas && !dtr) dtrDrops++;
    dtrWas  = dtr;
    sampled = true;

    // Armed only while a job is open: the host polls steadily only then. The
    // silence counts from the job's opening at the earliest.
    const uint32_t now = millis();
    const bool armed = machineContext == CTX_JOB;
    if (armed && !armedWas) armedMs = now;
    armedWas = armed;
    if (!armed) {
        dtrHeld = lost = false;
        lostWhy = nullptr;
        connLost = false;
        return;
    }
    if (!dtr) dtrHeld = true;
    const uint32_t quiet = now - heardMs < now - armedMs ? now - heardMs : now - armedMs;
    const bool silent = quiet > HOST_TIMEOUT_MS;
    lost = dtrHeld || silent;
    if (dtrHeld && !lostWhy) lostWhy = kPortClosed;

    const uint8_t why = jobReason;
    if (!lost || !resumable(why)) return;
    if (!lostWhy) lostWhy = kTimeout;
    if (why == JOB_PAUSED) {
        plannerJobSwap(JOB_PAUSED, JOB_CONN_LOST);
    } else {
        connLost = true;
        __dmb();
        // A hold already under way lands CONN_LOST; a late block's hold buffers
        // again, and is held from there.
        if (why != JOB_HOLDING) pauseRequested = true;
    }
}

bool hostWatchLost(void) { return lost; }

const char* hostWatchRefusal(void) {
    if (machineContext != CTX_JOB) return nullptr;
    return jobReason == JOB_CONN_LOST || dtrHeld ? lostWhy : nullptr;
}

void hostWatchReattached(void) {
    dtrHeld = lost = false;
    lostWhy = nullptr;
    connLost = false;
    heardMs = millis();
}

uint32_t hostWatchDtrDrops(void) { return dtrDrops; }
