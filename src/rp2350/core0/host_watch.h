// host_watch.h — is the host still there (docs/plans/conn-lost.md).
//
// While a job is open the host is lost when DTR drops (the port closed or the
// cable pulled) or nothing has arrived for HOST_TIMEOUT_MS (a host that hangs
// with the port open, counted only where the job waits on its records). Then
// the job's session is closed (STATUS_FLAG_HOST_LOST): a cutting job pauses,
// a move runs to its end, and records are refused until the job's JOB_HDR
// reattaches. A reopened port alone changes nothing.
#pragma once
#include <stdint.h>

// Long against the host's 100 ms poll: a false loss lifts the tool and marks
// the cut.
#define HOST_TIMEOUT_MS 5000

// A byte arrived from the host.
void hostWatchHeard(void);

// Once per loop: sample DTR, close the session, pause a cutting job.
void hostWatchTick(void);

// The job's session is closed (STATUS_FLAG_HOST_LOST, `get host`).
bool hostWatchLost(void);

// Why records are refused, the NACK_CONN_LOST text; nullptr when they aren't.
const char* hostWatchRefusal(void);

// The job's JOB_HDR came back: the session is open again.
void hostWatchReattached(void);

// DTR falls since power-on (survives `reset`).
uint32_t hostWatchDtrDrops(void);
