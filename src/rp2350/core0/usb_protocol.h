#pragma once
#include <Arduino.h>
#include <stdint.h>
#include "../ipc/shared_state.h"   // BUS_ADDR_MAX

// usb_protocol.h — the USB CDC wire contract between the host PC and Core 0
// (docs/reference/packets.md). Core 1 never sees a USB packet.
//
// THIS FILE IS MIRRORED BY web/src/wire/format/constants.ts.
// The two must agree byte for byte. Change one, change the other.

// ─── USB Wire Packets ─────────────────────────────────────────────────────────
// 0xAB (MicroSegment), 0xAC (tool packet), 0xAE (jog burst) and 0xA2 (the
// LAYER_HDR with a plunge scale k) are retired host → Pico; the data plane
// drops them as unknown bytes. 0xAB now carries NODEFLASH_READ_END, Pico → host.

// BEZIER record (62 bytes, little-endian, floats in work mm at the tip):
//   [0]      magic = 0xAD
//   [1]      flags  BEZIER_FLAG_*
//   [2]      seq
//   [3..34]  p0-p3 (x, y each)
//   [35..46] length, kappa_max, dkappa_max
//   [47..54] c2, c3 (t(s) coefficients; c1 is derived)
//   [55..56] nextBreakDist u16 mm: on a START or BREAK record, from p0 to the
//            next BREAK or END of the contour; 65535 = at least that far;
//            0 = unknown. 0 and ignored on other records.
//   [57..58] sweepMin, [59..60] sweepMax i16 deg: the unwrapped heading range
//            from p0 to the next BREAK or END, from p0's heading, rounded
//            outward, saturating.
//   [61]     CRC8 over bytes [0..60]
#define BEZIER_MAGIC       0xAD
#define BEZIER_PACKET_SIZE 62
#define BEZIER_SEQ_OFFSET  2
#define BEZIER_FLAG_START  0x01   // opens a contour; travel to p0 if elsewhere
#define BEZIER_FLAG_BREAK  0x02   // corner or cusp before this piece
#define BEZIER_FLAG_END    0x04   // closes the contour

// JOB_HDR (17 bytes, little-endian): opens a job from IDLE, in JOB.PREFLIGHT until
// `tool count` TOOL_HDRs are ACKed, then in JOB.PLACE until `place ok`. X and Y must
// be homed with softLimits on, every head's Z homed, and a configured laser answering.
//   [0]      magic = 0xB8
//   [1]      version (JOB_HDR_VERSION)
//   [2]      seq
//   [3..6]   job id        u32
//   [7..10]  record count  u32
//   [11..14] t             f32 mm
//   [15]     tool count    1..JOB_MAX_TOOLS
//   [16]     CRC8 over bytes [0..15]
#define JOB_HDR_MAGIC       0xB8
#define JOB_HDR_PACKET_SIZE 17
#define JOB_HDR_VERSION     1
#define JOB_MAX_TOOLS       4

// TOOL_HDR (21 bytes, little-endian). In JOB.PREFLIGHT it narrows the valid
// origins, one per tool. After a new layer's LAYER_HDR it checks the bbox at the
// actual origin, then the mount, zero and head, and opens the layer.
//   [0]      magic = 0xB9
//   [1]      tool id  (config `tools`)
//   [2]      seq
//   [3]      head     the head the tool goes on
//   [4..19]  xmin, xmax, ymin, ymax  f32, of the control points, work coordinates
//   [20]     CRC8 over bytes [0..19]
#define TOOL_HDR_MAGIC       0xB9
#define TOOL_HDR_PACKET_SIZE 21

// LAYER_HDR (20 bytes, little-endian). Outside JOB.PAUSED a new layer, held until
// its TOOL_HDR. In JOB.PAUSED it resumes from where the job stopped (`get
// resume_layer resume_record`), on the current tool and head: otherwise
// NACK_TOOL_CHANGE. The BEZIERs after it are numbered on from `record`; the first
// is a START.
//   [0]      magic = 0xA1
//   [1]      chamber  1..chamberCount; 0 for a tool without chambers
//   [2]      seq
//   [3..4]   layer    u16
//   [5..8]   record   u32, the next BEZIER's number within the layer
//   [9..12]  feed     f32 mm/s; 0 = the tool's cutFeed, then the machine's
//   [13..16] p        f32 plunge depth below the material top, mm
//   [17..18] t        u16 material thickness, µm
//   [19]     CRC8 over bytes [0..18]
// Work Z 0 is the bed: travel at work Z t + zClearance, the cut at t − p (t
// for a tool with `plunge: false`). NACK_BAD_FIELD for a p not finite, or on a
// plunging tool p ≤ 0 or p − t > maxOvercut.
#define LAYER_HDR_MAGIC       0xA1
#define LAYER_HDR_PACKET_SIZE 20

// ─── Node flash (the NODEFLASH context) ──────────────────────────────────────
// NODEFLASH_PAGE (520 bytes, host → Pico): one page of the target's flash.
// Sequenced like a BEZIER; its cumulative ACK advances once the node has
// written it, so at most NODEFLASH_SLOTS are outstanding (MSEG_NACK_FULL past
// that). A node failure is MSEG_NACK_NODE; the page behind it is dropped.
//   [0]       magic = 0xBD
//   [1]       0
//   [2]       seq
//   [3..6]    address u32, page-aligned
//   [7..518]  data
//   [519]     CRC8 over [0..518]
// NODEFLASH_READ (10 bytes, host → Pico): read a page-aligned range. Not
// sequenced: answered by one NODEFLASH_DATA per page, then NODEFLASH_READ_END,
// or a MSEG_NACK_NODE NACK in place of the rest.
//   [0] magic = 0xBE, [1..4] start u32, [5..8] length u32, [9] CRC8 over [0..8]
// NODEFLASH_DATA (518 bytes, Pico → host):
//   [0] magic = 0xBF, [1..4] address u32, [5..516] data, [517] CRC8 over [0..516]
// NODEFLASH_READ_END (6 bytes, Pico → host). 0xAB was the retired MicroSegment,
// host → Pico only:
//   [0] magic = 0xAB, [1..4] CRC-32 of the range, [5] CRC8 over [0..4]
#define NODEFLASH_PAGE_MAGIC     0xBD
#define NODEFLASH_PAGE_SIZE      520
#define NODEFLASH_READ_MAGIC     0xBE
#define NODEFLASH_READ_SIZE      10
#define NODEFLASH_DATA_MAGIC     0xBF
#define NODEFLASH_DATA_SIZE      518
#define NODEFLASH_READ_END_MAGIC 0xAB
#define NODEFLASH_READ_END_SIZE  6

// Inter-byte timeout for a half-received BEZIER or jog packet. A whole
// packet arrives in microseconds over USB CDC, so a gap this long means the
// host died or desynced mid-frame — orders of magnitude below
// CFG_RX_TIMEOUT_MS, which covers a multi-kilobyte transfer.
#define PACKET_RX_TIMEOUT_MS 50u

// ACK/NACK responses (Pico → Host):
//   ACK:  [0xAA] [expectedSeq] [0x00]   cumulative: seqs below expectedSeq accepted
//   NACK: [0xBC] [reason] [len] [text: len bytes] [CRC8 over the bytes before it]
//     reason: an MSEG_NACK_* code. text: ASCII, at most NACK_TEXT_MAX bytes, the
//     check that failed, in words; only on a code that ends the job, else len 0.
//     For display: the host matches the reason, never the words.
// 0xBB, the 3-byte NACK [0xBB] [reason] [detail], is retired: never emit.

#define MSEG_ACK         0xAA
#define MSEG_NACK        0xBC
#define MSEG_NACK_V1     0xBB   // retired; reserved so the value is not reused
#define NACK_TEXT_MAX    48

// ACKs are coalesced: because the ACK is cumulative, one frame can confirm a
// run of packets, and USB CDC charges per transaction rather than per byte.
// Pending ACKs are flushed when the input drains, when this many accumulate,
// and always before a NACK or a duplicate ACK.
#define ACK_COALESCE_MAX 8      // ≈ half a typical host window

// Binary status request/response (mirrors the text `get` state keys).
//
//   STATUS_REQ:  [0xA5]                                    (1 byte, no CRC)
//   STATUS_RSP:  [0xBA]                                    (39 bytes)
//     [0]      magic 0xBA
//     [1]      machineState
//     [2]      reason              — the current state's: job, jogging,
//                                   homing or probing; 0 otherwise
//     [3..4]   faults     u16 LE   — machineFaults() (core0/ops/machine.h)
//     [5..6]   nodeEnabled u16 LE  — bit n = bus node n
//     [7..8]   nodeHomed  u16 LE   — nodes holding an origin (originMask)
//     [9]      selection           — head index, FRAMES_ANCHOR, FRAMES_NONE
//     [10..11] tools[2]            — the id each head has mounted, head order;
//                                   0 none or no such head
//     [12..27] wpos[4]    f32 LE   — x/y/z/a, mm and degrees; NaN with no value
//     [28..29] bufCount   u16 LE   — planner blocks queued
//     [30..31] layer      u16 LE   — the job's executing record
//     [32..35] record     u32 LE     (plannerExecPoint); 0xFFFF, 0 with no job
//     [36]     context             — machineContext; the layer is set exactly
//                                   while it is CTX_JOB
//     [37]     flags               — bit 0 busy: machineMoving(), a step or
//                                   sequence live; what admission answers
//                                   `err busy` for; bit 1 placed:
//                                   placePlaced(), `place set` standing
//                                   in JOB.PLACE
//     [38]     CRC8 over [0..37]
//
// One frame, one coherent sample, in the node frame: the host is told nodes
// and the selection, never slots.
//
// Each layout has its own magic. The reader consumes fixed-length frames blind,
// so a host expecting another layout must fail on an unknown byte rather than
// mis-parse it and desync.
#define STATUS_REQ       0xA5
#define STATUS_RSP_V1    0xA6   // retired frames — never emit; reserved so the
#define STATUS_RSP_V2    0xA7   // values are not reused for something else
#define STATUS_RSP_V3    0xA4
#define STATUS_RSP_V4    0xA3
#define STATUS_RSP_V5    0xA0
#define STATUS_RSP       0xBA
#define STATUS_RSP_SIZE  39
#define STATUS_FLAG_BUSY   0x01
#define STATUS_FLAG_PLACED 0x02
#define STATUS_FLAG_HOST_LOST 0x04   // the job's session is closed; its JOB_HDR reattaches

// Binary `seqreset`: one byte, zeroes expectedSeq, replies ACK(0).
// The text command sits on the critical path of every stream start — the one
// text round-trip a session cannot avoid — dragging a pure data-plane session
// through the one-outstanding text plane. Replying with an ACK is exact ("I
// expect seq 0 next") and keeps the session on a single sink. The text alias
// stays for bring-up.
#define SEQRESET_MAGIC   0xA8

// Soft abort: one byte, no reply. Core 1 ramps to rest, flushes the ring
// and lands IDLE with position intact. Confirmation arrives on the status sink
// as the state settles — like `stop`, it correlates nothing, so it needs no ACK.
#define ABORT_MAGIC      0xA9

// Continuous jog (7 bytes): magic, direction per axis X, Y, Z, A (int8 −1/0/+1;
// one axis set: XY, Z or A, else NACK MIXED_AXES), speed (uint8, jogFeed ×
// speed/64, capped at maxFeed), CRC8 over [0..5]. Repeat it to keep the jog going: CJOG_DEADMAN_MS without one
// stops it. All-zero directions stop it. JOG_ACK when a jog starts, JOG_NACK
// when refused, nothing for a repeat. Its own magics, so a job's stream never
// reads a jog's reply as its own:
//   JOG_ACK:  [0xB6]
//   JOG_NACK: [0xB7] [reason]   reason: the MSEG_NACK_* codes
#define CJOG_MAGIC        0xAF
#define JOG_ACK           0xB6
#define JOG_NACK          0xB7
#define CJOG_PACKET_SIZE  7
#define CJOG_DEADMAN_MS   150u
// Stop a continuous jog: one byte, no reply. Ignored without one.
#define CJOG_STOP_MAGIC   0xB3

// ─── Config Blob Store (docs/system/config.md) ───────────────────────────────
// USB opcodes for the msgpack config blob. CFG_SET is two-phase: the host sends
// the header, the controller replies CFG_RDY (or CFG_NACK), then the host
// streams the payload.
// CFG_ACK shares 0xB3 with CJOG_STOP_MAGIC: each is read in one direction only.
#define CFG_SET_MAGIC     0xB0  // Host→Pico: config write — header, then (on RDY) payload
#define CFG_GET_MAGIC     0xB1  // Host→Pico: request the active blob
#define CFG_RDY           0xB2  // Pico→Host: header accepted — send payload
#define CFG_ACK           0xB3  // Pico→Host: blob committed
#define CFG_NACK          0xB4  // Pico→Host: rejected — next byte is the reason
#define CFG_DATA          0xB5  // Pico→Host: CFG_GET response header

#define CFG_MAX_BYTES     32768u // hard ceiling on a stored blob (8 flash sectors)
#define CFG_RX_TIMEOUT_MS 2000u  // inter-byte timeout during a CFG_SET transfer

#define CFG_NACK_CRC       0x01 // CRC32 mismatch on the staged blob
#define CFG_NACK_TOO_BIG   0x02 // length 0 or > CFG_MAX_BYTES
#define CFG_NACK_BAD_STATE 0x03 // not at rest in the idle context
#define CFG_NACK_FLASH     0x04 // filesystem unmounted, write failed, or readback verify failed
#define CFG_NACK_TIMEOUT   0x05 // transfer stalled — no byte within CFG_RX_TIMEOUT_MS
#define CFG_NACK_SCHEMA    0x06 // blob did not decode or failed validation (config_decode.h)

// The NACK and JOG_NACK reasons. 0x03, 0x05, 0x09 and 0x0E are unused.
#define MSEG_NACK_CRC    0x01
#define MSEG_NACK_FULL   0x02
#define MSEG_NACK_PAUSED 0x04   // record rejected — the job is paused or pausing
#define MSEG_NACK_BAD_STATE 0x06 // stream/jog rejected — wrong machine state
// Abort is a BARRIER: everything sent before it is discarded, everything after
// waits for IDLE. Distinct from BAD_STATE so the host can treat it as "retry
// shortly" rather than surfacing an error — accepting these would mean blending
// into a deceleration and ramping back up from an arbitrary velocity, at which
// point abort stops meaning anything definite.
#define MSEG_NACK_ABORTING  0x07
// A BEZIER record failed checkBezier, or broke contour framing or the chain.
#define MSEG_NACK_BAD_CURVE 0x08
// A CJOG packet moving more than one axis set: XY, Z, A.
#define MSEG_NACK_MIXED_AXES 0x0A
// A step or sequence holds the machine, or another kind of motion owns the
// ring: STATUS_FLAG_BUSY. The host waits and resends.
#define MSEG_NACK_BUSY       0x0B
// A TOOL_HDR naming a tool preflight declared already, or one it never declared.
#define MSEG_NACK_TOOL_LIST    0x0C
// A TOOL_HDR or LAYER_HDR whose tool id is not in the config.
#define MSEG_NACK_TOOL_UNKNOWN 0x0D
// A TOOL_HDR, or a resuming LAYER_HDR, whose tool is not mounted on its head or
// not zeroed, or whose head is not selected: not consumed. The job changes the
// tool or the head (JOB.TOOL_CHANGE, TOOL_WAIT); records are refused the same way
// meanwhile. The host resends from the header; in TOOL_WAIT only a header with
// its tool mounted and zeroed is taken.
#define MSEG_NACK_TOOL_CHANGE  0x0F
// A header whose head does not exist or has no A for its tool; whose
// tool's power node is missing, down or excluded; or a JOB_HDR whose laser node
// is down or excluded.
#define MSEG_NACK_TOOL_UNAVAILABLE 0x10
// Outside the travel: no work origin keeps a TOOL_HDR's box in range, the current
// one doesn't, a BEZIER past the work area or the soft range, or the bed mesh
// taking Z out of its range; a jog with no room that way.
#define MSEG_NACK_OUT_OF_RANGE 0x11
// An axis the job or jog needs is not homed, or a head's Z or A has no origin.
#define MSEG_NACK_NOT_HOMED    0x12
// No valid config, or the config lacks a value this needs: softLimits, maxFeed
// or maxAccel, a feed, the axis.
#define MSEG_NACK_NO_CONFIG    0x13
// A record out of the job's order: a BEZIER or LAYER_HDR before preflight ends
// or while a layer is held, a TOOL_HDR with none held, a header outside a job,
// a LAYER_HDR in PLACE or inside a contour.
#define MSEG_NACK_ORDER        0x14
// A field out of range or malformed: a JOB_HDR version or tool count, a TOOL_HDR
// box, a LAYER_HDR chamber, feed, thickness or p, a CJOG direction or speed.
#define MSEG_NACK_BAD_FIELD    0x15
// A LAYER_HDR in JOB.PAUSED not naming where the job stopped. The host holds;
// the status carries the resume point.
#define MSEG_NACK_NO_RESUME    0x16
// A NODEFLASH page or read the node refused or didn't answer. The text gives
// the address and the bus result: `0x01200 nak bad_arg`.
#define MSEG_NACK_NODE         0x17
// An axis the record or jog needs can't be put under control now: a LAYER_HDR
// whose head won't select (`head 1 not selected: node 5 timeout`), or a jog on
// an axis with no mapped node.
#define MSEG_NACK_AXIS_UNAVAILABLE 0x18
// A record while the job's session is closed (STATUS_FLAG_HOST_LOST). Only
// the job's own JOB_HDR is taken; the text says why and to reattach.
#define MSEG_NACK_CONN_LOST    0x19
// A reattaching JOB_HDR whose id isn't the open job's. The text gives the id.
#define MSEG_NACK_JOB_MISMATCH 0x1A
