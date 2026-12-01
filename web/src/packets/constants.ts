/**
 * format/constants.ts — wire-magic bytes and fixed packet sizes.
 *
 * The single source of truth for the magic-byte dispatch table the firmware
 * uses (docs/reference/packets.md). Each data-plane frame is keyed by its first
 * byte, so the magic constants here are imported by every per-format module
 * (packet, bezier, status, cfg) and by the link-layer demux.
 *
 * 0xAB (MicroSegment), 0xAC (tool packet) and 0xAE (jog burst) are retired.
 */

// ── BEZIER — 62-byte record, one annotated cubic (format/bezier.ts) ────────────
export const MAGIC_BEZIER = 0xad; // host → Pico: Bézier piece for the planner
export const BEZIER_SIZE = 62;
export const BEZIER_SEQ_OFFSET = 2;

// ── Job, tool and layer headers (format/layer.ts) ──────────────────────────────
export const MAGIC_JOB_HDR = 0xb8; // host → Pico: opens a job in JOB.PREFLIGHT
export const JOB_HDR_SIZE = 17;
export const JOB_HDR_VERSION = 1;
export const JOB_MAX_TOOLS = 4;
export const MAGIC_TOOL_HDR = 0xb9; // host → Pico: tool, head, bbox
export const TOOL_HDR_SIZE = 21;
export const MAGIC_LAYER_HDR = 0xa1; // host → Pico: chamber, layer, record, feed, p, t
export const LAYER_HDR_SIZE = 20;
export const LAYER_HDR_SEQ_OFFSET = 2;

// ── Continuous jog — 7-byte deadman packet and its stop byte (format/cjog.ts) ──
export const MAGIC_CJOG = 0xaf; // host → Pico: held jog, repeated while held
export const CJOG_SIZE = 7;
export const CJOG_SPEED_ONE = 64; // speed byte for 1× jogFeed
export const CJOG_DEADMAN_MS = 150; // silence after which the Pico stops the jog
// Silence after which the controller pauses an open job (host_watch.h).
export const HOST_TIMEOUT_MS = 3000;
export const MAGIC_CJOG_STOP = 0xb3; // host → Pico: one byte, no reply
// A jog's replies have their own magics, so a stream never reads them as its own.
export const MAGIC_JOG_ACK = 0xb6; // Pico → host: one byte, a jog started
export const MAGIC_JOG_NACK = 0xb7; // Pico → host: [magic, code], code a Nack

// ── Status plane — binary mirror of `get` (state, pos, queued time) ───────────
// Each layout has its own magic; the
// retired ones are reserved, never emitted, and rejected by name rather than
// mis-parsed — see format/status.ts parseStatusRsp for the message.
export const MAGIC_STATUS_REQ = 0xa5; // host → Pico: one-byte request, no payload/CRC
export const MAGIC_STATUS_RSP = 0xba; // Pico → host: 39-byte status snapshot
export const MAGIC_STATUS_RSP_V1 = 0xa6; // retired 9-byte frame; reserved, never emitted
export const MAGIC_STATUS_RSP_V2 = 0xa7; // retired 31-byte frame; reserved, never emitted
export const MAGIC_STATUS_RSP_V3 = 0xa4; // retired 36-byte frame; reserved, never emitted
export const MAGIC_STATUS_RSP_V4 = 0xa3; // retired 37-byte frame; reserved, never emitted
export const MAGIC_STATUS_RSP_V5 = 0xa0; // retired 38-byte frame; reserved, never emitted
export const STATUS_RSP_SIZE = 39;
/** STATUS_RSP `flags` bit: a step or sequence is live; admission answers `err busy`. */
export const STATUS_FLAG_BUSY = 0x01;
/** STATUS_RSP `flags` bit: `place set` stands in JOB.PLACE. */
export const STATUS_FLAG_PLACED = 0x02;
/** STATUS_RSP `flags` bit: the job's session is closed until its JOB_HDR reattaches. */
export const STATUS_FLAG_HOST_LOST = 0x04;
/** Heads STATUS_RSP carries a tool for (CFG_MAX_HEADS). */
export const STATUS_HEADS = 2;

// ── Stream control replies (Pico → host) ────────────────────────────────────────
// ACK, 3 bytes. Cumulative ACK: byte[1] = the next wire
// seq the Pico wants (i.e. every packet below was accepted), so a lost or stale
// ACK self-heals on the next one and a duplicate is idempotent. The sender
// decodes the advance in 8-bit rolling space, clamped to the in-flight window.
export const MAGIC_ACK = 0xaa;
// NACK: [magic, code, len, text, crc8] (packets/nack.ts). 0xBB, the 3-byte
// [magic, code, detail], is retired: reserved, never emitted.
export const MAGIC_NACK = 0xbc;
export const MAGIC_NACK_V1 = 0xbb;

// ── Binary stream control (host → Pico) — single-byte, no payload/CRC ──────────
// SEQRESET zeroes expectedSeq and replies ACK(0) — keeps stream start on the
// data plane instead of dragging it through the one-outstanding text plane.
// ABORT is a soft stop: ramps to rest, flushes the ring, lands IDLE with
// position intact. Fire-and-forget; confirmation arrives on the
// status sink as the state settles.
export const MAGIC_SEQRESET = 0xa8;
export const MAGIC_ABORT = 0xa9;

// ── Config plane magics — CFG blob push/pull over the data plane ────────────────
// CFG_SET/GET are host→Pico
// requests; the Pico replies with CFG_RDY (header accepted, send payload),
// CFG_ACK (committed), CFG_NACK (rejected — next byte is the reason), or
// CFG_DATA (the GET response: 9-byte header + opaque payload). The header
// pack/unpack helpers + the CFG NACK reasons live in cfg.ts.
export const MAGIC_CFG_SET = 0xb0; // host → Pico: header, then (on RDY) payload
export const MAGIC_CFG_GET = 0xb1; // host → Pico: request the active blob
export const MAGIC_CFG_RDY = 0xb2; // Pico → host: header accepted — send payload
export const MAGIC_CFG_ACK = 0xb3; // Pico → host: blob committed
export const MAGIC_CFG_NACK = 0xb4; // Pico → host: rejected — next byte is the reason
export const MAGIC_CFG_DATA = 0xb5; // Pico → host: CFG_GET response (9 + length)