# Fresh v0.3.3 release notes

Fresh v0.3.3 follows v0.3.2 and promotes the external SPI NOR quad-I/O
support introduced in v0.3.3-rc.1, with additional startup diagnostics
and persistence hardening.

## External SPI NOR storage

- Add native ESP-IDF quad-I/O reads ([PR #31](https://github.com/ZekStack/fresh/pull/31)).
  `FreshSPIFlashReadMode::FastRead` remains the default; select
  `FreshSPIFlashReadMode::QuadIO` explicitly. Managed buses require WP
  and HOLD pins alongside MOSI, MISO, SCLK and CS. Externally owned buses
  must already be initialized for quad I/O. See the [storage guide](storage.md).
- Yield to FreeRTOS idle tasks every 64 KiB during large blank-partition
  probes, addressing task-watchdog starvation during blank-media
  provisioning ([PR #34](https://github.com/ZekStack/fresh/pull/34)).

## Startup diagnostics

- Preserve model-load diagnostics after a failed initialization, until a
  new initialization attempt reaches storage setup.
- Expose the storage ID and individual snapshot and journal statuses and
  messages through `FreshModelLoadInfo`. Initialization failures identify
  the failed model count and first failed model with underlying results
  ([PR #33](https://github.com/ZekStack/fresh/pull/33)).

## Background persistence

- Bound ordinary background journal sync to one dirty model per page,
  with up to 16 records and a 32 KiB record-data budget per page. An
  individually valid larger record may occupy its own page.
- Continue pending work promptly, rotate through dirty models, and pace
  background preparation and writes to allow idle tasks to run.
- Apply exponential retry backoff after storage errors. Explicit forced
  synchronization bypasses the background paging and retry delay;
  manifest changes still require all referenced models to be durable.
  Checkpoints are deferred until the model's pending journal records
  have been included ([PR #35](https://github.com/ZekStack/fresh/pull/35)).

## Compatibility

- Existing persisted journal, snapshot and backup formats are unchanged.
- Strata remains pinned to `v0.1.4`.
- Ordinary mutations remain RAM-first with asynchronous persistence.
  Quad-I/O is opt-in; existing FastRead configurations remain supported.

## Verification and release

- CI includes executable host journal regression tests, source audits,
  lint and example compilation for the supported ESP32 targets.
- Hardware qualification is separate from CI. Before deploying
  MX25L25645G with a 32 MiB partition, verify JEDEC ID, quad-enable
  behavior, persistent read/write/erase across the 16 MiB boundary
  and at the final sector, blank-media provisioning, mount/unmount,
  power-loss recovery and sustained journal synchronization.
- The release tag must point to the merged v0.3.3 preparation commit.
  The existing tag-triggered CI workflow publishes the GitHub release
  only after its required checks succeed.

See also the [v0.3.3-rc.1 release notes](release-notes-0.3.3-rc.1.md).
