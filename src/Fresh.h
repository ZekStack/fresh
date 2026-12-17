#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>
#include <FS.h>
#include <Print.h>
#include <Stream.h>
#include <Strata.h>
#include <strata/freertos/BinarySemaphore.h>
#include <strata/freertos/Task.h>
#include "FreshStorage.h"
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(ESP32)
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

enum class FreshStatus : uint8_t {
	Ok,
	NotInitialized,
	AlreadyInitialized,
	InvalidArgument,
	FileSystemError,
	StorageUnavailable,
	ModelExists,
	ModelNotFound,
	DocumentNotFound,
	InvalidModel,
	ValidationFailed,
	OutOfMemory,
	UnsupportedOperation,
	CorruptData,
	StorageFull,
	SizeLimitExceeded,
	Busy,
	BackupNotRunning,
	Cancelled,
	Timeout,
	InternalError,
};

enum class FreshCompressionType : uint8_t {
	MessagePack,
};

enum class FreshModelType : uint8_t {
	General,
	Stream,
};

enum class FreshReturn : uint8_t {
	None,
	ChangedDocs,
	AllDocs,
};

enum class FreshEventType : uint8_t {
	ModelCreated,
	ModelDropped,
	ModelRenamed,
	DocumentCreated,
	DocumentUpdated,
	DocumentDeleted,
	StreamAppended,
	SyncStarted,
	SyncFinished,
	BackupStarted,
	BackupFinished,
	BackupCancelled,
	BackupError,
};

enum class FreshLoadStatus : uint8_t {
	LoadedOk,
	LoadedWithRecoveredJournal,
	LoadedWithCorruptSnapshot,
	LoadedWithCorruptJournal,
	FailedToLoad,
	Quarantined,
};

enum class FreshRecoveryPolicy : uint8_t {
	Strict,
	QuarantineFailedModels,
	// Also retry a model once when its snapshot loads but journal I/O fails.
	// If it still cannot be read, preserve the model and its files in quarantine.
	QuarantineFailedModelsAndUnreadableJournals,
};

enum class FreshTaskStackConstraint : uint8_t {
	None,
	StorageRequiresInternal,
};

struct FreshConfig {
	uint32_t syncIntervalMS = 5000;
	UBaseType_t syncTaskPriority = 1;
	BaseType_t syncTaskCore = tskNO_AFFINITY;
	uint32_t syncTaskStackSize = 8192;
	Strata::MemoryPolicy memory{
	    .allocation = Strata::Placement::PreferExternal,
	    .taskStack = Strata::Placement::Internal,
	};
	FreshCompressionType compressionType = FreshCompressionType::MessagePack;
	FreshModelType defaultModelType = FreshModelType::General;
	uint32_t snapshotRecordThreshold = 128;
	size_t snapshotBytesThreshold = 32 * 1024;
	size_t backupBufferSize = 8 * 1024;
	size_t minFreeBytes = 4096;
	size_t maxDocumentBytes = 16 * 1024;
	size_t maxJournalRecordBytes = 32 * 1024;
	size_t maxSnapshotBytes = 256 * 1024;
	size_t maxJournalBytes = 1024 * 1024;
	FreshRecoveryPolicy recoveryPolicy = FreshRecoveryPolicy::Strict;
};

struct FreshDeinitOptions {
	bool sync = true;
	uint32_t timeoutMS = 2000;
};

struct FreshResult {
	bool result = false;
	FreshStatus status = FreshStatus::InternalError;
	std::string message;
	JsonDocument doc;
	size_t affectedCount = 0;

	explicit operator bool() const {
		return result;
	}

	static FreshResult success(const char *message = "ok", size_t affectedCount = 0);
	static FreshResult failure(FreshStatus status, const char *message, size_t affectedCount = 0);
};

// Describes the persistence phase and payload responsible for the most recent
// sync outcome. No document contents or credentials are retained.
enum class FreshSyncStage : uint8_t {
	None,
	Preflight,
	JournalWrite,
	SnapshotWrite,
	ManifestWrite,
	Verification,
	Cleanup,
};

enum class FreshSyncPayload : uint8_t {
	None,
	Journal,
	Snapshot,
	Manifest,
};

struct FreshSyncReport {
	FreshStatus status = FreshStatus::Ok;
	FreshSyncStage stage = FreshSyncStage::None;
	FreshSyncPayload payload = FreshSyncPayload::None;
	std::string modelName;
	std::string message;
	size_t expectedBytes = 0;
	size_t actualBytes = 0;
	size_t limitBytes = 0;
	bool attemptedWrite = false;
};

struct FreshRecoveryListing {
	std::vector<FreshDirectoryEntry> entries;
	size_t skippedEntries = 0;
};

// Offline, read-only access to an existing, caller-mounted VFS directory.
// No mount, database startup, format, repair or garbage collection.
// Keep the source offline and stable for the entire inspection/export.
class FreshRecovery {
  public:
	explicit FreshRecovery(std::string mountedDatabasePath);
	// Use "" for the database root and entry.path for each child.
	FreshResult inspect(const std::string &directory, FreshRecoveryListing &listing) const;
	FreshResult exportArtifact(const std::string &path, Print &output) const;
	// Report independently valid records, including those after a bad frame.
	// Candidates can be stale. The visitor must not modify the source.
	FreshResult salvageSegment(const std::string &path,
	                           const std::function<bool(size_t, const JsonDocument &)> &visitor) const;

  private:
	std::string _root;
};

using FreshInitResult = FreshResult;

struct FreshValidationResult {
	bool result = false;
	std::string message;

	explicit operator bool() const {
		return result;
	}
};

struct FreshEvent {
	FreshEventType type = FreshEventType::SyncFinished;
	std::string modelName;
	std::string previousModelName;
	std::string documentId;
	size_t affectedCount = 0;
	FreshResult result;
};

enum class FreshBackupError : uint8_t {
	None,
	AlreadyRunning,
	NotRunning,
	Cancelled,
	SerializationFailed,
	FileSystemError,
	OutOfMemory,
};

enum class FreshBackupState : uint8_t {
	NotRunning,
	Queued,
	Running,
	Finished,
	Cancelled,
	Error,
};

struct FreshBackupStatus {
	FreshBackupState state = FreshBackupState::NotRunning;
	FreshResult result = FreshResult::failure(FreshStatus::BackupNotRunning, "backup not running");

	explicit operator bool() const {
		return static_cast<bool>(result);
	}
};

struct FreshBackupInfo {
	size_t progress = 0;
	size_t total = 0;
	size_t size = 0;
	size_t estimatedSize = 0;
	FreshBackupError error = FreshBackupError::None;
	FreshResult result;
};

struct FreshBackupOptions {
	std::vector<std::string> modelNames;
};

struct FreshBackupEstimate {
	size_t totalBytes = 0;
	size_t modelCount = 0;
	size_t recordCount = 0;
};

struct FreshBackupModelMetadata {
	std::string name;
	FreshModelType type = FreshModelType::General;
	size_t recordCount = 0;
};

struct FreshBackupMetadata {
	uint16_t containerVersion = 0;
	uint64_t generatedAt = 0;
	size_t totalBytes = 0;
	size_t modelCount = 0;
	size_t recordCount = 0;
	bool legacyFormat = false;
	std::vector<FreshBackupModelMetadata> models;
};

enum class FreshRestoreMode : uint8_t {
	ReplaceSelected,
	ReplaceAll,
};

struct FreshRestoreOptions {
	FreshRestoreMode mode = FreshRestoreMode::ReplaceSelected;
	std::vector<std::string> protectedModels;
};

struct FreshGarbageCollectionResult {
	size_t scannedDirectories = 0;
	size_t removedDirectories = 0;
	size_t reclaimedBytes = 0;
	size_t failedDirectories = 0;
};

struct FreshGarbageCollectionDiagnostics {
	bool attempted = false;
	bool degraded = false;
	std::string message;
	FreshGarbageCollectionResult result;
};

struct FreshStorageInfo {
	FreshStorageType type = FreshStorageType::LittleFS;
	FreshStorageState state = FreshStorageState::Uninitialized;
	std::string name;
	std::string mountPath;
	int nativeError = 0;
	size_t openFileCount = 0;
	size_t applicationOpenFileCount = 0;
	size_t internalOpenFileCount = 0;
	size_t maxOpenFiles = 0;
	uint64_t totalBytes = 0;
	uint64_t usedBytes = 0;
	uint64_t freeBytes = 0;
};

struct FreshModelLoadInfo {
	std::string modelName;
	FreshModelType modelType = FreshModelType::General;
	FreshLoadStatus status = FreshLoadStatus::LoadedOk;
	bool degraded = false;
	std::string message;
	// Underlying load results, including errors hidden by recovery classification.
	std::string storageId;
	FreshStatus snapshotStatus = FreshStatus::Ok;
	std::string snapshotMessage;
	FreshStatus journalStatus = FreshStatus::Ok;
	std::string journalMessage;
};

struct FreshDiagnostics {
	std::vector<FreshModelLoadInfo> modelLoads;
	size_t degradedModelCount = 0;
	FreshGarbageCollectionDiagnostics garbageCollection;
	uint64_t syncAttempts = 0;
	uint64_t syncSuccesses = 0;
	uint64_t syncFailures = 0;
	uint64_t consecutiveSyncFailures = 0;
	uint32_t lastSuccessfulSyncMs = 0;
	FreshSyncReport lastSyncFailure;
	Strata::Placement allocationPlacement = Strata::Placement::Default;
	Strata::Placement requestedSyncTaskStackPlacement = Strata::Placement::Internal;
	Strata::Placement effectiveSyncTaskStackPlacement = Strata::Placement::Internal;
	Strata::Region syncTaskStackRegion = Strata::Region::Unknown;
	FreshTaskStackConstraint syncTaskStackConstraint = FreshTaskStackConstraint::None;
	size_t syncTaskStackHighWaterMarkBytes = 0;
	Strata::Placement backupBufferPlacement = Strata::Placement::Default;
	Strata::Region backupBufferRegion = Strata::Region::Unknown;
};

struct FreshModelInfo {
	std::string name;
	FreshModelType type = FreshModelType::General;
	size_t recordCount = 0;
};

struct FreshModelListResult {
	bool result = false;
	FreshStatus status = FreshStatus::InternalError;
	std::string message;
	std::vector<FreshModelInfo> models;
	size_t affectedCount = 0;

	explicit operator bool() const {
		return result;
	}
};

struct FreshRecordRetrieveOptions {
	size_t offset = 0;
	size_t limit = 0;
	bool reverse = false;
};

using FreshStreamRetrieveOptions = FreshRecordRetrieveOptions;

struct FreshStreamAppendOptions {
	size_t maxEntries = 0;
};

class Fresh;
class FreshModel;
class FreshBackupPrint;
struct FreshBackupModelSnapshot;
struct FreshBackupPlan;
struct FreshBackupRuntimeState;
struct FreshMutex;
struct FreshPendingRecord;

// Internal process-lifetime allocation hooks. Fresh and FreshModel shadow these
// with instance-aware helpers so owned JSON follows FreshConfig::memory.
ArduinoJson::Allocator &FreshJsonAllocator(Strata::Placement placement);
FreshResult FreshCloneJson(
    JsonDocument &target,
    JsonVariantConst source,
    const char *label,
    Strata::Placement placement
);

using FreshPredicate = std::function<bool(const JsonDocument &)>;
using FreshBoolValidator = std::function<bool(const JsonDocument &)>;
using FreshResultValidator = std::function<FreshValidationResult(const JsonDocument &)>;
using FreshEventCallback = std::function<void(FreshEvent)>;
using FreshSyncCallback = std::function<void(FreshResult)>;
using FreshSyncDetailedCallback = std::function<void(const FreshSyncReport &)>;
using FreshBackupCallback = std::function<void(FreshBackupInfo)>;
using FreshTimeCallback = std::function<uint64_t()>;

class FreshModel {
  public:
	FreshModel() = default;

	explicit operator bool() const;

	std::string name() const;
	FreshModelType type() const;

	FreshResult setValidator(FreshBoolValidator validator);
	FreshResult setValidator(FreshResultValidator validator);

	FreshResult create(JsonDocument &doc);
	FreshResult append(JsonDocument &doc);
	FreshResult append(JsonDocument &doc, const FreshStreamAppendOptions &options);

	FreshResult findById(const char *id) const;
	FreshResult findById(const std::string &id) const;
	FreshResult find(FreshPredicate predicate, bool stopAtFirst = false) const;
	FreshResult listRecords(
	    const FreshRecordRetrieveOptions &options = FreshRecordRetrieveOptions()
	) const;

	template <typename T> FreshResult findOne(const char *field, const T &value) const {
		return find([field, value](const JsonDocument &doc) { return doc[field] == value; }, true);
	}

	FreshResult replaceById(const char *id, const JsonDocument &replacement);
	FreshResult replaceById(const std::string &id, const JsonDocument &replacement);
	FreshResult updateById(
	    const char *id,
	    const JsonDocument &patch,
	    FreshReturn returnMode = FreshReturn::None
	);
	FreshResult updateById(
	    const std::string &id,
	    const JsonDocument &patch,
	    FreshReturn returnMode = FreshReturn::None
	);
	FreshResult updateOne(
	    FreshPredicate predicate,
	    const JsonDocument &patch,
	    FreshReturn returnMode = FreshReturn::None
	);
	FreshResult update(
	    FreshPredicate predicate,
	    const JsonDocument &patch,
	    FreshReturn returnMode = FreshReturn::None
	);

	FreshResult deleteById(const char *id);
	FreshResult deleteById(const std::string &id);
	FreshResult deleteOne(FreshPredicate predicate);
	FreshResult deleteMany(FreshPredicate predicate);

	FreshResult retrieve() const;
	FreshResult retrieve(const FreshStreamRetrieveOptions &options) const;
	FreshResult retrieve(
	    FreshPredicate predicate,
	    const FreshStreamRetrieveOptions &options = FreshStreamRetrieveOptions()
	) const;
	FreshResult streamTo(Print &out) const;

  private:
	friend class Fresh;
	friend struct FreshBackupModelSnapshot;
	struct State;

	FreshModel(Fresh *owner, std::shared_ptr<State> state);
	FreshResult validateLocked(
	    bool requireType = false,
	    FreshModelType requiredType = FreshModelType::General,
	    const char *unsupportedMessage = "unsupported operation"
	) const;
	ArduinoJson::Allocator &FreshJsonAllocator() const;
	ArduinoJson::Allocator &FreshJsonAllocator(Strata::Placement placement) const;
	FreshResult FreshCloneJson(JsonDocument &target, JsonVariantConst source, const char *label) const;
	FreshResult FreshCloneJson(
	    JsonDocument &target,
	    JsonVariantConst source,
	    const char *label,
	    Strata::Placement placement
	) const;
	FreshResult FreshBuildJournalRecord(
	    Fresh &owner,
	    FreshPendingRecord &record,
	    size_t maxJournalRecordBytes
	) const;

	Fresh *_owner = nullptr;
	std::shared_ptr<State> _state;
};

struct FreshModelResult {
	bool result = false;
	FreshStatus status = FreshStatus::InternalError;
	std::string message;
	FreshModel model;
	size_t affectedCount = 0;

	explicit operator bool() const {
		return result;
	}
};

class Fresh {
  public:
	Fresh();
	~Fresh();

	Fresh(const Fresh &) = delete;
	Fresh &operator=(const Fresh &) = delete;

	// Convenience overload using FreshLittleFSStorage with default settings.
	FreshResult init(const char *dbPath, const FreshConfig &config = FreshConfig());
	FreshResult init(
	    const char *dbPath,
	    const FreshConfig &config,
	    std::unique_ptr<FreshStorage> storage
	);

	template <
	    typename TStorage,
	    typename Storage = std::remove_cv_t<std::remove_reference_t<TStorage>>,
	    typename = std::enable_if_t<std::is_base_of_v<FreshStorage, Storage>>
	>
	FreshResult init(
	    const char *dbPath,
	    const FreshConfig &config,
	    TStorage &&storage
	) {
		static_assert(
		    !std::is_lvalue_reference_v<TStorage>,
		    "move the storage into Fresh with std::move(storage)"
		);
		return init(
		    dbPath,
		    config,
		    std::make_unique<Storage>(std::forward<TStorage>(storage))
		);
	}

	FreshResult deinit(const FreshDeinitOptions &options = FreshDeinitOptions());
	// Formats the complete configured storage volume and starts an empty database.
	FreshResult format();

	FreshModel model(const char *modelName);
	FreshModelListResult listModels() const;
	FreshModelResult createModel(const char *modelName);
	FreshModelResult createModel(const char *modelName, FreshModelType type);
	FreshResult dropModel(const char *modelName);
	// Stage removal of a quarantined model only. As with dropModel, sync
	// publishes the manifest before cleanup and releases the name for reuse.
	FreshResult discardQuarantinedModel(const char *modelName);
	FreshResult dropModels(std::initializer_list<const char *> modelNames);
	FreshResult dropAllModels();
	FreshResult renameModel(const char *oldName, const char *newName);

	FreshResult flush();
	FreshResult forceSyncAsync();
	FreshResult forceSync();

	FreshStorageAccess storage();
	FreshStorageInfo storageInfo() const;
	FreshResult storageInfo(FreshStorageInfo &result) const;
	// Startup model diagnostics remain available after a failed initialization
	// until the next initialization attempt reaches storage setup.
	FreshDiagnostics diagnostics() const;
	FreshResult collectGarbage(FreshGarbageCollectionResult &result);

	FreshResult estimateBackup(
	    const FreshBackupOptions &options,
	    FreshBackupEstimate &estimate
	) const;
	FreshResult startBackup(const FreshBackupOptions &options = FreshBackupOptions());
	size_t readBackup(uint8_t *buffer, size_t length, uint32_t timeoutMS = 0);
	FreshBackupStatus backupStatus() const;
	FreshResult cancelBackup();
	FreshResult inspectBackup(Stream &input, FreshBackupMetadata &metadata) const;
	FreshResult inspectBackup(
	    const uint8_t *data,
	    size_t length,
	    FreshBackupMetadata &metadata
	) const;
	FreshResult backupImport(Stream &input);
	FreshResult backupImport(Stream &input, const FreshRestoreOptions &options);
	FreshResult backupImport(const uint8_t *data, size_t length);
	FreshResult backupImport(
	    const uint8_t *data,
	    size_t length,
	    const FreshRestoreOptions &options
	);
	FreshResult restoreBackup(Stream &input, const FreshRestoreOptions &options);
	FreshResult restoreBackup(
	    const uint8_t *data,
	    size_t length,
	    const FreshRestoreOptions &options
	);

	void onSync(FreshSyncCallback callback);
	void onSyncDetailed(FreshSyncDetailedCallback callback);
	void onEvent(FreshEventCallback callback);
	void onTimeGet(FreshTimeCallback callback);
	void onBackupStart(FreshBackupCallback callback);
	void onBackupProgress(FreshBackupCallback callback);
	void onBackupEnd(FreshBackupCallback callback);
	void onBackupError(FreshBackupCallback callback);

	const char *eventToString(FreshEventType type) const;
	const char *backupStateToString(FreshBackupState state) const;
	const char *backupErrorToString(FreshBackupError error) const;
	const char *loadStatusToString(FreshLoadStatus status) const;
	const char *statusToString(FreshStatus status) const;

	FreshResult checkPayloadSize(size_t payloadBytes, size_t limit, const char *label) const;
	FreshResult recordToJson(const FreshPendingRecord &record, JsonDocument &out);

  private:
	friend class FreshModel;
	friend class FreshBackupPrint;
	friend class FreshStorageAccess;

	class SyncTaskHandleView {
	  public:
		explicit SyncTaskHandleView(const Strata::FreeRTOS::Task &task) noexcept : _task(&task) {
		}

		operator TaskHandle_t() const noexcept {
			return _task != nullptr ? _task->handle() : nullptr;
		}

	  private:
		const Strata::FreeRTOS::Task *_task = nullptr;
	};

	enum class Lifecycle : uint8_t {
		Uninitialized,
		Running,
		Formatting,
		FinalSync,
		StopRequested,
		WaitingForTaskExit,
		Stopped,
	};

	static void syncTaskThunk(void *arg);

	void syncLoop();
	uint64_t now();
	void emitEvent(FreshEvent event);
	void emitSync(const FreshResult &result, FreshSyncReport report);
	ArduinoJson::Allocator &FreshJsonAllocator() const;
	ArduinoJson::Allocator &FreshJsonAllocator(Strata::Placement placement) const;
	FreshResult FreshCloneJson(JsonDocument &target, JsonVariantConst source, const char *label) const;
	FreshResult FreshCloneJson(
	    JsonDocument &target,
	    JsonVariantConst source,
	    const char *label,
	    Strata::Placement placement
	) const;
	Strata::Placement effectiveSyncTaskStackPlacement() const;
	FreshTaskStackConstraint currentSyncTaskStackConstraint() const;
	FreshResult startSyncTask(const char *failureMessage);
	void updateMemoryDiagnostics();

	FreshResult validateConfig(const FreshConfig &config) const;
	FreshResult initWithStorage(
	    const char *dbPath,
	    const FreshConfig &config,
	    std::unique_ptr<FreshStorage> storage
	);
	std::string modelPath(const std::string &storageId) const;
	std::string modelFile(const std::string &storageId, const char *fileName) const;
	FreshResult allocateUniqueStorageId(
	    const std::set<std::string> &reservedStorageIds,
	    std::string &storageId
	) const;
	FreshResult ensureDir(const std::string &path);
	FreshResult checkFreeSpace(size_t requiredBytes) const;
	FreshResult readManifest();
	FreshResult writeManifest(
	    const JsonDocument &manifest,
	    size_t expectedPayloadBytes = 0,
	    FreshSyncReport *report = nullptr
	);
	FreshResult applyRecord(const std::shared_ptr<FreshModel::State> &state, const FreshPendingRecord &record);
	FreshResult loadSnapshot(const std::shared_ptr<FreshModel::State> &state, bool advanceSequence = true);
	FreshResult loadJournal(const std::shared_ptr<FreshModel::State> &state, bool advanceSequence = true);
	FreshResult loadModel(const std::shared_ptr<FreshModel::State> &state, FreshModelLoadInfo &info);
	struct BackgroundSync {
		std::string afterModel;
		bool moreWork = false;
		bool modelFailure = false;
	};
	FreshResult syncDirty(bool force, BackgroundSync *background = nullptr);
	FreshResult syncDirtyImpl(
	    bool force, FreshSyncReport &report, bool &hadWork, BackgroundSync *background
	);

	bool backupWriteByte(uint8_t byte);
	void runBackupIfRequested();
	bool isBackupCancelled();
	FreshResult stageDrop(const char *modelName, bool quarantineOnly);
	bool hasQuarantinedModelsLocked() const;
	FreshResult validateBackupOptionsLocked(const FreshBackupOptions &options) const;
	FreshResult prepareBackupPlan(const FreshBackupOptions &options, FreshBackupPlan &plan) const;
	void callBackupStart(FreshBackupInfo info);
	void callBackupProgress(FreshBackupInfo info);
	void callBackupEnd(FreshBackupInfo info);
	void callBackupError(FreshBackupInfo info);

	FreshConfig _config;
	FreshDiagnostics _diagnostics;
	std::unique_ptr<FreshStorage> _storage;
	std::string _rootPath;
	Lifecycle _lifecycle = Lifecycle::Uninitialized;
	bool _initialized = false;
	bool _stopping = false;
	bool _stopTask = false;
	bool _manifestDirty = false;
	bool _forceSyncRequested = false;
	bool _syncTaskStarted = false;
	uint32_t _manifestEpoch = 0;
	uint64_t _nextPendingSequence = 1;
	uint64_t _databaseRevision = 1;
	Strata::FreeRTOS::Task _syncTask;
	SyncTaskHandleView _syncTaskHandle{_syncTask};
	Strata::FreeRTOS::BinarySemaphore _syncTaskExited;
	std::map<std::string, std::shared_ptr<FreshModel::State>> _models;
	std::unique_ptr<FreshMutex> _mutex;
	std::unique_ptr<FreshMutex> _syncMutex;

	FreshSyncCallback _onSync;
	FreshSyncDetailedCallback _onSyncDetailed;
	FreshEventCallback _onEvent;
	FreshTimeCallback _onTimeGet;
	FreshBackupCallback _onBackupStart;
	FreshBackupCallback _onBackupProgress;
	FreshBackupCallback _onBackupEnd;
	FreshBackupCallback _onBackupError;
	mutable std::unique_ptr<FreshBackupRuntimeState> _backup;
};

inline ArduinoJson::Allocator &Fresh::FreshJsonAllocator() const {
	return ::FreshJsonAllocator(_config.memory.allocation);
}

inline ArduinoJson::Allocator &Fresh::FreshJsonAllocator(Strata::Placement placement) const {
	return ::FreshJsonAllocator(placement);
}

inline FreshResult Fresh::FreshCloneJson(
    JsonDocument &target,
    JsonVariantConst source,
    const char *label
) const {
	return ::FreshCloneJson(target, source, label, _config.memory.allocation);
}

inline FreshResult Fresh::FreshCloneJson(
    JsonDocument &target,
    JsonVariantConst source,
    const char *label,
    Strata::Placement placement
) const {
	return ::FreshCloneJson(target, source, label, placement);
}

inline ArduinoJson::Allocator &FreshModel::FreshJsonAllocator() const {
	return ::FreshJsonAllocator(
	    _owner != nullptr ? _owner->_config.memory.allocation : Strata::Placement::PreferExternal
	);
}

inline ArduinoJson::Allocator &FreshModel::FreshJsonAllocator(Strata::Placement placement) const {
	return ::FreshJsonAllocator(placement);
}

inline FreshResult FreshModel::FreshCloneJson(
    JsonDocument &target,
    JsonVariantConst source,
    const char *label
) const {
	const Strata::Placement placement =
	    _owner != nullptr ? _owner->_config.memory.allocation : Strata::Placement::PreferExternal;
	return ::FreshCloneJson(target, source, label, placement);
}

inline FreshResult FreshModel::FreshCloneJson(
    JsonDocument &target,
    JsonVariantConst source,
    const char *label,
    Strata::Placement placement
) const {
	return ::FreshCloneJson(target, source, label, placement);
}

#include "storage/FreshLittleFSStorage.h"
#include "storage/FreshSDStorage.h"
