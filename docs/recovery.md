# Recovering a damaged Fresh database

If data may be missing, stop writers and preserve the original media first. Copy
the image or export the raw files before attempting repairs. Do not format the
volume, run garbage collection or create a new database at the same path.

## Choose a startup policy

`FreshConfig::recoveryPolicy` defaults to `FreshRecoveryPolicy::Strict`. If a
model cannot load, initialization fails. Read `db.diagnostics().modelLoads` before
retrying. Each entry identifies the model, storage ID, load status, snapshot
result and journal result.

When the application can safely run with some models unavailable, opt in before
calling `init()`.

```cpp
FreshConfig config;
config.recoveryPolicy = FreshRecoveryPolicy::QuarantineFailedModels;
FreshResult started = db.init("/db", config, std::move(storage));
const auto diagnostics = db.diagnostics();
for (const auto &load : diagnostics.modelLoads) {
    if (load.status == FreshLoadStatus::Quarantined) {
        Serial.printf("Unavailable model %s (%s)\n",
                      load.modelName.c_str(), load.storageId.c_str());
    }
}
if (!started) return;
```

`QuarantineFailedModels` isolates model corruption when the manifest can still
identify the model. A filesystem error reading a journal still blocks startup.

Use `FreshRecoveryPolicy::QuarantineFailedModelsAndUnreadableJournals` to also
handle journal read errors. If the snapshot loads and journal replay reports
`FileSystemError`, Fresh retries the model once from a clean state. If the same
error persists after a successful snapshot load, Fresh quarantines the model
and preserves its files. The next open attempts to load it again.

Mount failures, unreadable manifests and resource failures can still
prevent startup. Decide which unavailable models require the application to
stay in recovery mode. In particular, avoid seeding defaults or activating
hardware that depends on missing configuration.

Fresh reserves each quarantined name and storage ID. `model()` returns an
invalid handle, `listModels()` omits it, and create, drop and rename operations
cannot reuse or remove it. Sync can persist changes to healthy models while
leaving the quarantined files untouched. Fresh skips startup garbage collection
when a model loads in a degraded state. Quarantine is reevaluated on each open.

When the owner explicitly considers a quarantined model disposable, call
`discardQuarantinedModel(name)`. Healthy and missing names are rejected.
This stages a destructive drop. Normal sync publishes both manifest slots before
deleting the model directory tree. For immediate recreation during maintenance,
run `forceSync()`, check `diagnostics().modelLoads` and then create the
replacement model. Before publication a restart can rediscover the quarantine.
After publication the discarded model is no longer part of the database and its
name is released even if removing the old directory fails (leaving any
unremoved directory as an orphan for garbage collection). Do not delete files by
hand.

Full backups and selections containing a quarantined model fail. To save the
available data, pass an explicit, **nonempty** list of healthy model names to
`estimateBackup()` and `startBackup()`. Label that archive as partial. An empty
selection requests a full backup. In-memory import and full replacement
remain blocked while any model is quarantined.

A durable `ReplaceSelected` restore can preserve isolated models. Explicitly
list **every** quarantined name in `protectedModels` after checking that its
owner can stay offline. For example, to keep one unavailable log stream
while restoring configuration from an archive that excludes the stream,
use the following options.

```cpp
FreshRestoreOptions options;
options.mode = FreshRestoreMode::ReplaceSelected;
options.protectedModels = {"RecentLog"};
FreshResult result = db.restoreBackup(input, options);
```

Fresh rejects the restore if a quarantined name is missing from the list
or the archive contains any protected name. A successful restore keeps the
quarantined registry entries, storage IDs and files intact. Those models
remain unavailable until they can load successfully on a future open.
Whole-volume `format()` remains destructive.

## Inspect and export files offline

`FreshRecovery` works independently of `Fresh::init()`, even when no manifest
can be decoded. It never mounts a volume, starts tasks,
creates directories, writes to the source, repairs files or runs cleanup.

Use a trusted, already-mounted **absolute VFS database directory**. If the mount
point is `/fresh-flash` and the logical database path is `/db`, pass
`/fresh-flash/db`. A failed initialization normally releases its mount. Arrange
a separate read-only mount of the original media or work on a copy. Disable
format-on-failure, format-if-blank and growth on mount. A filesystem or wear
levelling driver may itself write during mounting or reading. If a truly
read-only mount is unavailable, image the media first. Keep the tree stable
throughout export and use a destination outside the source volume.

```cpp
// 'destination' is a Print connected to a separate file or transport.
FreshResult saveArtifact(Print &destination, const std::string &storageId) {
    FreshRecovery source("/fresh-flash/db");
    FreshRecoveryListing listing;
    FreshResult result = source.inspect("models/" + storageId, listing);
    if (!result) return result;
    for (const auto &entry : listing.entries) {
        if (!entry.isDirectory && entry.name == "snapshot.a.msgpack") {
            return source.exportArtifact(entry.path, destination);
        }
    }
    return FreshResult::failure(FreshStatus::FileSystemError, "snapshot unavailable");
}
```

Start with `inspect("", listing)` to enumerate the root. Pass a directory's
`entry.path` back to `inspect()` to list its children. Export each regular file
separately, retaining its relative path and byte length. Preserve all manifest
slots, model directories, snapshot descriptors, segments, journals and unknown
files. Fresh copies corrupt and unrecognized payloads verbatim. Treat the
exports as sensitive data.

Only relative paths with ASCII letters, digits, underscores, hyphens and dots
within each component are accepted. Components cannot be empty or end in a
dot. POSIX symbolic links and special files are excluded. On ESP32 use the
supported LittleFS or FatFS volumes without symlinks. Check
`listing.skippedEntries` for unsafe names, unreadable entries and unsupported
file types or sizes. If any entries are skipped, keep the full image for
further analysis.

`exportArtifact()` streams in 512-byte chunks. Check the result and compare
`affectedCount` with the listed size. Discard partial output on failure and
verify the destination independently. Raw artifacts require offline recovery
or analysis. Only a Fresh backup archive can be passed to the restore APIs.

## Salvage individual records

After preserving a raw copy, `salvageSegment` can recover valid frames on both
sides of a damaged record. The callback receives the byte offset and a document
valid during the call. Return false to stop. A partial result reports
`CorruptData` and the number of records delivered in `affectedCount`.

```cpp
auto result = recovery.salvageSegment(segmentPath,
    [&](size_t offset, const JsonDocument &candidate) {
        return saveCandidateForReview(offset, candidate);
    });
```

The scanner checks the frame header, payload checksum and MessagePack object.
It does not establish that a segment is current, apply subsequent journal
deletes or validate application policy. Review candidates offline before
importing them into a clean database. Protect exports like the original data.
