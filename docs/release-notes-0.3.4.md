# Fresh v0.3.4 release notes

Fresh v0.3.4 improves write responsiveness during background persistence
([PR #37](https://github.com/ZekStack/fresh/pull/37)).

- Capture bounded journal pages under the database mutex, then encode and write
  them after releasing it.
- Build ordinary checkpoints from a private replay at the durable sequence.
  Capture an immutable view for new models and journal repairs.
- Retry model-local storage failures independently, keep healthy journals
  draining after optional checkpoint failures, and repair torn journals before
  appending again.
- Share immutable records between live model state, scans, and pending journals.

The host regression suite covers concurrent creates during a paused background
checkpoint, journal replay after an oversized checkpoint, and a partial append
followed by repair and reopen. ESP32-P4 runtime verification is separate from CI.
Strata remains pinned to `v0.1.4`.

See the [v0.3.3 release notes](release-notes-0.3.3.md) for the previous release.
