// host_watch.h — is the host still there (docs/plans/conn-lost.md).
//
// While a job is open the host is lost when DTR drops (the port closed or the
// cable pulled) or nothing has arrived for HOST_TIMEOUT_MS (a host that hangs
// with the port open). A job that can resume holds and lands JOB.CONN_LOST.
// A DTR drop also latches in the operator's stages, PLACE and TOOL_WAIT,
// since whoever reopens the port is a new session without the stream. Either
// way records are refused until the job's JOB_HDR reattaches.
#pragma once
#include <stdint.h>

// Long against the host's 100 ms poll: a false loss lifts the tool and marks
// the cut.
#define HOST_TIMEOUT_MS 5000

// A byte arrived from the host.
void hostWatchHeard(void);

// Once per loop: sample DTR, and hold the job for a lost host.
void hostWatchTick(void);

// The host is lost (`get host`).
bool hostWatchLost(void);

// Why records are refused, the NACK_CONN_LOST text; nullptr when they aren't.
const char* hostWatchRefusal(void);

// The job's JOB_HDR came back: the loss is over.
void hostWatchReattached(void);

// DTR falls since power-on (survives `reset`).
uint32_t hostWatchDtrDrops(void);
