# API reference

## Fresh lifecycle

```cpp
FreshInitResult init(
    const char* databasePath,
    const FreshConfig& config = FreshConfig()
);
```

Creates the default LittleFS backend.

```cpp
template <typename Storage>
FreshInitResult init(
    const char* databasePath,
    const FreshConfig& config,
    Storage&& storage
);
```

Moves an explicit `FreshStorage` backend into Fresh, mounts it, loads the database, and starts the sync task.

```cpp
FreshResult format();
```

Formats the complete configured storage volume, invalidates existing file and model handles, creates an empty durable database, and restarts the sync task. This deletes application and unrelated files as well as Fresh data. Built-in backends support formatting; custom backends must opt in. See [Formatting storage](format.md).

```cpp
FreshResult deinit(
    const FreshDeinitOptions& options = FreshDeinitOptions()
);
```

Performs final persistence by default, stops the sync task, unmounts the backend, and destroys it. Returns `FreshStatus::Busy` while an application `FreshFile` is open or while formatting is active.

## Storage access

```cpp
FreshStorageAccess storage();
```

Returns a lightweight facade for the active backend. It does not expose mount, unmount, or format operations.

### Availability and information

```cpp
bool available() const;
bool exists(const char* path) const;
FreshResult exists(const char* path, bool& exists) const;
FreshResult fileSize(const char* path, size_t& size) const;
FreshResult info(FreshStorageInfo& info) const;
FreshStorageInfo info() const;
```

The overloads returning `FreshResult` distinguish a missing file from a storage failure.

### Directories

```cpp
FreshResult ensureDirectory(const char* path) const;
FreshResult createDirectory(const char* path) const;
FreshResult removeDirectory(const char* path) const;
FreshResult listDirectory(
    const char* path,
    std::vector<FreshDirectoryEntry>& entries
) const;
```

`ensureDirectory()` creates missing parent directories. `createDirectory()` creates one level and succeeds when that directory already exists.

### Files

```cpp
FreshResult open(
    const char* path,
    FreshOpenMode mode,
    FreshFile& file
) const;

FreshResult writeFile(
    const char* path,
    const uint8_t* data,
    size_t length
) const;

FreshResult readFile(
    const char* path,
    uint8_t* buffer,
    size_t capacity,
    size_t& bytesRead
) const;

FreshResult removeFile(const char* path) const;
FreshResult rename(
    const char* source,
    const char* target,
    bool replaceExisting = false
) const;
```

Use `writeFile()` and `readFile()` for bounded complete-file operations. Use `open()` for streaming or large files.

## FreshFile

`FreshFile` is move-only and derives from Arduino `Stream`/`Print` for integration with existing streaming APIs.

```cpp
explicit operator bool() const;
int available();
int read();
int read(uint8_t* buffer, size_t length);
int peek();
size_t write(uint8_t byte);
size_t write(const uint8_t* buffer, size_t length);
bool seek(size_t position);
size_t position() const;
size_t size() const;
int error() const;
FreshResult sync();
FreshResult close();
FreshResult syncAndClose();
```

Every operation is serialized by the file state's mutex. `syncAndClose()` is the normal durability boundary for application output. `format()` force-closes tracked files without syncing them because the complete volume is about to be destroyed.

## Models

```cpp
FreshModelResult createModel(const char* name);
FreshModelResult createModel(const char* name, FreshModelType type);
FreshModel model(const char* name);
FreshModelListResult listModels() const;
FreshResult renameModel(const char* oldName, const char* newName);
FreshResult dropModel(const char* name);
FreshResult dropAllModels();
```

`dropAllModels()` preserves application and unrelated files. Use `format()` only when the entire configured volume should be recreated.

### General-model records

```cpp
FreshResult create(JsonDocument& document);
FreshResult findById(const char* id) const;
FreshResult find(FreshPredicate predicate, bool stopAtFirst = false) const;
FreshResult listRecords(const FreshRecordRetrieveOptions& options = {}) const;
FreshResult replaceById(const char* id, const JsonDocument& replacement);
FreshResult updateById(const char* id, const JsonDocument& patch, FreshReturn mode = FreshReturn::None);
FreshResult update(FreshPredicate predicate, const JsonDocument& patch, FreshReturn mode = FreshReturn::None);
FreshResult deleteById(const char* id);
FreshResult deleteMany(FreshPredicate predicate);
```

### Stream-model records

```cpp
FreshResult append(JsonDocument& document);
FreshResult append(JsonDocument& document, const FreshStreamAppendOptions& options);
FreshResult retrieve(const FreshStreamRetrieveOptions& options = {}) const;
FreshResult streamTo(Print& output) const;
```

## Persistence

```cpp
FreshResult flush();
FreshResult forceSyncAsync();
FreshResult forceSync();
FreshResult collectGarbage(FreshGarbageCollectionResult& result);
FreshDiagnostics diagnostics() const;
```

`flush()` writes captured journal records and makes new models or repairs durable
when a snapshot is required. `forceSync()` also checkpoints models with journal data.
Writes accepted after the captured cutoff can remain pending.

Background journal pages release the database mutex before encoding and writing.
Ordinary checkpoints replay durable data privately, so live reads and mutations
can continue during compaction. A failed optional checkpoint is retried per
model. Fresh still drains that model's journal and continues syncing other
models. A partial journal write instead requires a verified repair snapshot
before Fresh appends to that journal again.

### Structured sync diagnostics

The existing `onSync(FreshSyncCallback)` callback remains supported. Applications
may additionally register `onSyncDetailed(FreshSyncDetailedCallback)` to receive
an owned `FreshSyncReport` with the failing stage (`Preflight`,
`JournalWrite`, `SnapshotWrite`, `ManifestWrite`, or `Cleanup`), payload
kind, model name (empty for database-wide failures), expected and observed
MessagePack byte counts, size limit, and error message/status.

`FreshDiagnostics` also exposes `syncAttempts`, `syncSuccesses`,
`syncFailures`, `consecutiveSyncFailures`, `lastSuccessfulSyncMs` (uptime
milliseconds), and `lastSyncFailure`. These values are in-memory diagnostics,
not durable records. No database document values are included.

A sync attempt that has dirty work produces exactly one pair of callbacks.
Early failures are reported too; no-op successful flushes do not emit callbacks.
Callbacks are invoked without holding the database mutex, so a callback may
safely call read-only inspection methods such as `diagnostics()`. Fresh keeps
the recursive synchronization completion barrier until callbacks return to
preserve shutdown and final-sync ordering. Do not call blocking persistence or
lifecycle operations from a callback, or block it unnecessarily.

`FreshSyncReport` retains the library's existing `std::string` convention. On a
failed synchronization the report is moved into `FreshDiagnostics::lastSyncFailure`
instead of copying its strings. The detailed callback receives a `const` reference
valid only during that callback; copy values that must be retained. On
`OutOfMemory`, `FreshSyncReport::message` is intentionally empty to avoid adding
another string copy during failure reporting; `FreshResult::message` remains
available through `onSync` or the synchronous method's return value. The numeric
status, payload, stage, model name already captured before the failure, and byte
counts remain available. This avoids extra diagnostic-string copies, but it does
not claim all `std::string` or callback allocations are OOM-safe.

`attemptedWrite` is true only after the relevant persistent mutation begins:
a successful writable-file open (which may already truncate a slot), or the
start of cleanup/removal. Serialization and preflight rejections before opening
a writable file leave it false. `Verification` identifies failures during the
read-back verification of a written durable slot; `Cleanup` identifies removal
and journal-cleanup failures. `attemptedWrite` describes the reported phase,
not whether an earlier phase in the same synchronization wrote any data.

A snapshot whose entire serialized model exceeds `maxSnapshotBytes` is rejected
with `SizeLimitExceeded`, even if every individual record is smaller than
`maxDocumentBytes`. This change does not split a model into multiple snapshots
or increase the current size limits. A preflight/write size disagreement is
reported as `InternalError` before the durable slot is written.

## Backup

```cpp
FreshResult estimateBackup(const FreshBackupOptions&, FreshBackupEstimate&) const;
FreshResult startBackup(const FreshBackupOptions& options = {});
size_t readBackup(uint8_t* buffer, size_t length, uint32_t timeoutMS = 0);
FreshBackupStatus backupStatus() const;
FreshResult cancelBackup();
FreshResult inspectBackup(Stream& input, FreshBackupMetadata& metadata) const;
FreshResult restoreBackup(Stream& input, const FreshRestoreOptions& options);
```

A backup archive can be written to the selected backend with `db.storage().open()`; the archive path must be outside the protected database root.

## Callbacks

```cpp
void onSync(FreshSyncCallback callback);
void onEvent(FreshEventCallback callback);
void onTimeGet(FreshTimeCallback callback);
void onBackupStart(FreshBackupCallback callback);
void onBackupProgress(FreshBackupCallback callback);
void onBackupEnd(FreshBackupCallback callback);
void onBackupError(FreshBackupCallback callback);
```

Callbacks are notification hooks. Do not call blocking lifecycle, persistence, backup, or storage operations directly from a callback. Schedule work on another task instead.
