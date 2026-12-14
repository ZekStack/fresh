# Durable storage in Fresh 0.4.0-rc.1

This release changes the on-media database format. The existing v2 backup
container stays compatible. Before upgrading a device with valuable data,
export a backup using the prior firmware and verify it off-device. Provision
a blank target and restore the archive. Keep the original media or image until
the restored database has reopened successfully. Downgrading requires the same
precautions. Switching filesystem types requires separate provisioning.

## Choosing a backend

On raw SPI NOR, use `FreshSPIFlashConfig::fileSystem = FreshFileSystem::LittleFS`
and leave `formatOnMountFailure` disabled. Set `formatIfBlank` only if a fully
erased chip should be provisioned. The external default remains FatFS for
applications that already configure that device. See [storage](storage.md)
for internal flash, SD and eMMC options. Filesystem-level consistency during
power cuts depends on the selected backend. FatFS can lose metadata despite
file syncs. Never probe an unknown volume by mounting a sequence of writable
filesystems.

## Commit and recovery boundaries

Mutations initially change RAM. Check the return from `flush()` for critical
changes before acknowledging them externally. A successful flush drains
captured changes to durable journal pages or a checkpoint. `forceSync()`
also requests checkpointing. [Journal pages](journal.md) commit independently.
A request spanning multiple pages or models can leave a committed prefix.

The manifest and snapshot descriptors use schema 5, in version 2 slots.
Each slot has magic, version, generation, exact payload length and a CRC-32
covering the little-endian generation, length and MessagePack payload.
Fresh publishes an empty registry before allocating the first model. A missing
registry alongside model data requires recovery. A journal alone never
establishes a model baseline.

Each model directory holds two small snapshot descriptors, the current
segments and, between checkpoints, a journal. Each descriptor records the
storage ID, type, record count, checkpoint sequence and ordered segment
references. A segment's name contains its originating generation and position.
Its reference includes byte count, record count and CRC-32. Segment files pack
up to 128 records within a 16 KiB target. A larger document occupies a segment
alone. Each frame has four little-endian 32-bit fields followed by MessagePack.

| Offset | Field |
| --- | --- |
| 0 | Magic `FRC5` |
| 4 | Payload length |
| 8 | Payload CRC-32 |
| 12 | CRC-32 of the preceding 12 bytes |

Checkpointing captures immutable records, measures them and encodes one
segment at a time. Unchanged segments are reused after exact byte comparison.
Inserts, deletes and changing record sizes can shift subsequent boundaries.
Changed segments are written under fresh names, synchronized and read back.
The first valid descriptor publishes the generation. The second mirrors it
before journal removal and reclamation of obsolete segments. A reset during
publication leaves the old baseline and journal or the new baseline with
covered journal sequences ignored. Durable restore stages the same format
under new storage IDs before changing the registry.

The normal storage footprint is one live set of segments plus metadata and
journals. Reserve working space for changed segments, directory metadata,
filesystem garbage collection, backups and simultaneous old and new restore
data. A wholesale rewrite can temporarily require another model's worth of
space. `maxSnapshotBytes` bounds aggregate MessagePack document bytes, excluding
frames. `maxJournalBytes` limits each journal to 1 MiB by default. An append
that would cross the limit requires a checkpoint instead. Failed persistence
must be surfaced to the caller. A full volume or oversized model can prevent
further durable writes.

Use [read-only recovery](recovery.md) to export damaged data. An invalid
committed frame blocks its model. Never assume that skipping a delete,
restriction, permission change or stream eviction is safe. Checksums detect
accidental damage. Fully missing data or a lost suffix ending at a valid
commit boundary can require an independent backup.

## Qualification

The host suite reconstructs torn journals, missing pages, damaged records,
partial descriptors, interrupted segment writes, overlapping journal and
checkpoint generations, cleanup, restore and quarantine. It also checks
allocation failures and bounded journal rollover.

On sacrificial hardware, run repeated randomized power cuts during append,
both syncs, checkpoint publication, cleanup, backup restore and provisioning.
Track acknowledged records independently on the host. Cold boot after each
cut and compare recovered IDs, values, stream order and deleted records.
Test low free space, 16 MiB address crossing, final-sector access, watchdog
latency, remount and repeated erase cycles. Report the chip, software
versions, partition geometry, workload, worst-case latency and failed cuts.
A host simulation cannot establish physical flash reliability.
