#pragma once
#include <stdint.h>

// A job's tool change (docs/plans/motion-sessions.md, JB4 and JT). A TOOL_HDR or
// resuming LAYER_HDR whose tool is not mounted on its head, or not zeroed (no work
// Z set), or whose head is not selected while the bus is busy, is NACKed
// (NACK_TOOL_CHANGE) and holds the job; once the ring is dry the job is in
// TOOL_CHANGE:
//   * the tool mounted and zeroed: select the head, then back;
//   * the tool mounted, not zeroed: select the head, park every Z, then
//     TOOL_WAIT; the tool stays on;
//   * otherwise the sequence SEQ_TOOL_CHANGE, the stop: select the head and
//     unmount it (tool 0), park every Z, turn its A to machine 0 if it has
//     `unlockRange` (LEGS), a line to the mount position (RING). Then
//     TOOL_WAIT: `mount`, `unmount` (any head), `jog`, `select`, `wzero`,
//     `wclear z`, `goto probe` and `goto mount` are admitted.
// The change goes back to PAUSED, whatever it came from. A new layer's change
// drops its held header: once in TOOL_CHANGE the resume point is that layer's
// first record, on the change's tool and head. Only a LAYER_HDR naming the
// resume point leaves TOOL_WAIT: with the tool mounted on its head and zeroed
// the job goes back to PAUSED and the header resumes it there, as any resume;
// otherwise it is NACK_TOOL_CHANGE again. A refusal after the NACK fails the
// change (sequenceFail), which ends the job.

// The header for layer `layer`, from `record`, wants `tool` on `head`. False
// if the job cannot hold for it now.
bool toolChangeBegin(uint8_t head, uint8_t tool, uint16_t layer, uint32_t record);

// The head and tool the change wants: what a resume in TOOL_WAIT runs on.
void toolChangeWant(uint8_t* head, uint8_t* tool);

// The job is holding for a change: records, and headers outside TOOL_WAIT, are
// NACK_TOOL_CHANGE.
bool toolChangeHolding(void);

// The job is in TOOL_WAIT.
bool toolChangeWaiting(void);

// A header in TOOL_WAIT wants `tool` on `head`: with it mounted and zeroed and
// nothing moving, select the head and go back. False to NACK it.
bool toolChangeLeave(uint8_t head, uint8_t tool);

// From the Core 0 loop, after sequenceTick.
void toolChangeTick(void);
