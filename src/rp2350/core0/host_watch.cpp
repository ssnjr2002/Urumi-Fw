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
static const char* lostWhy  = nullptr;   // set while the session is closed

void hostWatchHeard(void) { heardMs = millis(); }

// The stages that cut, or wait on the host's records to: silence closes the
// session only in these, and a closed session pauses them.
static bool cutting(uint8_t why) {
    return why == JOB_RUNNING || why == JOB_DWELL ||
           (why == JOB_BUFFERING && plannerLayerOpened());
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
    if (!armed) { lostWhy = nullptr; return; }

    const uint8_t why = jobReason;
    if (!lostWhy) {
        const uint32_t quiet = now - heardMs < now - armedMs ? now - heardMs : now - armedMs;
        if (!dtr) lostWhy = kPortClosed;
        else if (quiet > HOST_TIMEOUT_MS && cutting(why)) lostWhy = kTimeout;
    }
    // Every pass: a late block's hold buffers again and is paused from there.
    // A move, or a stage at rest, is left as it is. A job still in preflight
    // has moved nothing and can't be reattached partway: it ends.
    if (lostWhy && cutting(why) && !pauseRequested) pauseRequested = true;
    if (lostWhy && why == JOB_PREFLIGHT) plannerClosePreflight();
}

bool hostWatchLost(void) { return lostWhy != nullptr; }

const char* hostWatchRefusal(void) { return lostWhy; }

void hostWatchReattached(void) {
    lostWhy = nullptr;
    heardMs = millis();
}

uint32_t hostWatchDtrDrops(void) { return dtrDrops; }
