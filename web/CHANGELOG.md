# Changelog

Each release of `urumi-host`, newest first. Versions follow
[semver](https://semver.org/); while the major is 0, a minor release may
break code.

## 0.4.0 — 2026-12-02

### Added

* A session reattaches to a job whose host was lost. The status carries the
  `HOST_LOST` flag, and the wire gains `NACK_CONN_LOST` and
  `NACK_JOB_MISMATCH`. A session that finds a job open, or meets
  `CONN_LOST` while sending, resets the sequence, resends the job's
  `JOB_HDR` and follows the job's stage.
* `Session.holdText`: the text of the NACK that started the hold.
* `link.session(job, { closeWhenDone: true })`: `run()` closes the job once
  the session is done. Off by default.
* `Commands.wclear(axes?)`, the counterpart of `wzero`.
* `NACK_AXIS_UNAVAILABLE` (0x18): an axis the record or jog needs can't be
  put under control.
* The simulator models the lost host, the reattach, `wclear`, and refuses a
  second `wzero z` on a zeroed head.

### Changed

* A wrong job id is the controller's `JOB_MISMATCH`; the host's own
  job-mismatch hold is gone.
* The simulator's refusal texts follow the firmware.

### Fixed

* `done` waits for a status taken after the last ACK, so it no longer turns
  true before the last record is cut.
* A reattach counts its header's ACK. Reattached into a tool change, the
  session waits for `TOOL_WAIT` and sends the held layer header once.

## 0.3.0 — 2026-11-30

The first release under this name; it replaces `urumi-toolpath` 0.1.0.

* The library is split into subpaths: `transport` (with `/webserial`,
  `/node` and `/sim`), `packets`, `config`, `toolpath` and `link`. There is
  no root import.
* `link` drives the controller: `Link`, `Session`, `JobSource`, `Commands`
  and `CJog`.
* `packets` names every wire code (`names`), and `MachineStatus` reads them
  out (`stateName`, `reasonName`, `faultNames`).
* `toolpath` loads an SVG into tool layers, each with its `problem`, and
  builds a job from them.

See the [host API](../docs/reference/host-api/README.md) for every export.
