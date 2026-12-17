#include "Fresh.h"
#include "internal/FreshInternal.h"
#include "internal/FreshMemory.h"
#include "internal/FreshStorageContext.h"
#include "storage/FreshLittleFSStorage.h"

#include <algorithm>
#include <ctime>
#include <utility>

FreshResult FreshCollectGarbageStorage(
    const std::string &rootPath,
    FreshGarbageCollectionResult &result,
    bool &attempted
);

namespace {

TickType_t FreshRemainingTicks(uint32_t startedAt, uint32_t timeoutMS, bool &expired) {
	if (timeoutMS == UINT32_MAX) {
		expired = false;
		return portMAX_DELAY;
	}
	const uint32_t elapsed = millis() - startedAt;
	if (elapsed >= timeoutMS) {
		expired = true;
		return 0;
	}
	expired = false;
	const uint32_t remainingMS = timeoutMS - elapsed;
	const TickType_t ticks = pdMS_TO_TICKS(remainingMS);
	return ticks == 0 ? 1 : ticks;
}

} // namespace

FreshResult FreshResult::success(const char *message, size_t affectedCount) {
	FreshResult result;
	result.result = true;
	result.status = FreshStatus::Ok;
	result.message = message != nullptr ? message : "ok";
	result.affectedCount = affectedCount;
	return result;
}

FreshResult FreshResult::failure(FreshStatus status, const char *message, size_t affectedCount) {
	FreshResult result;
	result.result = false;
	result.status = status;
	result.message = message != nullptr ? message : "error";
	result.affectedCount = affectedCount;
	return result;
}

Fresh::Fresh()
    : _syncTaskExited(Strata::FreeRTOS::BinarySemaphore::create()),
      _mutex(std::make_unique<FreshMutex>()),
      _syncMutex(std::make_unique<FreshMutex>()),
      _backup(std::make_unique<FreshBackupRuntimeState>()) {
}

Fresh::~Fresh() {
	if (_storage) {
		_storage->setApplicationFileAcceptance(false);
		_storage->closeApplicationFiles(true);
	}

	FreshResult shutdown = deinit(FreshDeinitOptions{.sync = true, .timeoutMS = UINT32_MAX});
	if (!shutdown) {
		if (_storage) {
			_storage->setApplicationFileAcceptance(false);
			_storage->closeApplicationFiles(false);
		}
		deinit(FreshDeinitOptions{.sync = false, .timeoutMS = UINT32_MAX});
	}

	if (_storage) {
		_storage->setApplicationFileAcceptance(false);
		_storage->closeAllFiles(false);
		_storage->unmount();
		_storage.reset();
	}
}

FreshTaskStackConstraint Fresh::currentSyncTaskStackConstraint() const {
	if (_storage != nullptr &&
	    _storage->syncTaskStackRequirement() == FreshTaskStackRequirement::Internal) {
		return FreshTaskStackConstraint::StorageRequiresInternal;
	}
	return FreshTaskStackConstraint::None;
}

Strata::Placement Fresh::effectiveSyncTaskStackPlacement() const {
	return currentSyncTaskStackConstraint() == FreshTaskStackConstraint::StorageRequiresInternal
	           ? Strata::Placement::Internal
	           : _config.memory.taskStack;
}

void Fresh::updateMemoryDiagnostics() {
	_diagnostics.allocationPlacement = _config.memory.allocation;
	_diagnostics.requestedSyncTaskStackPlacement = _config.memory.taskStack;
	_diagnostics.effectiveSyncTaskStackPlacement = effectiveSyncTaskStackPlacement();
	_diagnostics.syncTaskStackConstraint = currentSyncTaskStackConstraint();
	_diagnostics.syncTaskStackRegion =
	    _syncTask.valid() ? _syncTask.stackRegion() : Strata::Region::Unknown;
	_diagnostics.syncTaskStackHighWaterMarkBytes =
	    _syncTask.valid() ? _syncTask.stackHighWaterMarkBytes() : 0;
	_diagnostics.backupBufferPlacement = _backup->buffer.placement();
	_diagnostics.backupBufferRegion = _backup->buffer.region();
}

FreshResult Fresh::startSyncTask(const char *failureMessage) {
	(void)_syncTaskExited.tryTake();
	_stopTask = false;

	_syncTask = Strata::FreeRTOS::Task::create(
	    Fresh::syncTaskThunk,
	    this,
	    Strata::FreeRTOS::TaskConfig{
	        .name = "fresh-sync",
	        .stackBytes = _config.syncTaskStackSize,
	        .stackPlacement = effectiveSyncTaskStackPlacement(),
	        .priority = _config.syncTaskPriority,
	        .affinity = static_cast<std::int32_t>(_config.syncTaskCore),
	    }
	);
	if (!_syncTask.valid()) {
		_syncTaskStarted = false;
		return FreshResult::failure(
		    FreshStatus::InternalError,
		    failureMessage != nullptr ? failureMessage : "failed to create sync task"
		);
	}

	_syncTaskStarted = true;
	updateMemoryDiagnostics();
	return FreshResult::success("sync task started");
}

FreshResult Fresh::validateConfig(const FreshConfig &config) const {
	if (!_syncTaskExited.valid()) {
		return FreshResult::failure(FreshStatus::OutOfMemory, "failed to allocate sync task exit signal");
	}
	if (_mutex == nullptr || !_mutex->valid() || _syncMutex == nullptr || !_syncMutex->valid() ||
	    _backup == nullptr || !_backup->mutex.valid()) {
		return FreshResult::failure(FreshStatus::OutOfMemory, "failed to allocate Fresh synchronization primitives");
	}
	if (!Strata::validMemoryPolicy(config.memory)) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "invalid memory policy");
	}
	if (config.syncIntervalMS == 0) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "sync interval must be greater than zero");
	}
	if (config.syncTaskStackSize == 0) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "sync task stack size must be greater than zero");
	}
	if (config.syncTaskPriority >= configMAX_PRIORITIES) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "sync task priority is out of range");
	}
	if (config.syncTaskCore != tskNO_AFFINITY &&
	    (config.syncTaskCore < 0 || config.syncTaskCore >= static_cast<BaseType_t>(portNUM_PROCESSORS))) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "sync task core is out of range");
	}
	if (config.recoveryPolicy != FreshRecoveryPolicy::Strict &&
	    config.recoveryPolicy != FreshRecoveryPolicy::QuarantineFailedModels &&
	    config.recoveryPolicy != FreshRecoveryPolicy::QuarantineFailedModelsAndUnreadableJournals) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "invalid recovery policy");
	}
	if (config.compressionType != FreshCompressionType::MessagePack) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "unsupported compression type");
	}
	if (config.backupBufferSize == 0 || config.backupBufferSize > FreshMaxBackupBufferBytes) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "backup buffer size is out of range");
	}
	if (config.maxDocumentBytes == 0 || config.maxDocumentBytes > FreshMaxPersistedPayloadBytes) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "document size limit is out of range");
	}
	if (!config.maxJournalBytes) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "journal budget must be positive");
	}
	if (config.maxJournalRecordBytes == 0 ||
	    config.maxJournalRecordBytes > FreshMaxPersistedPayloadBytes) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "journal record size limit is out of range");
	}
	if (config.maxSnapshotBytes == 0 || config.maxSnapshotBytes > FreshMaxPersistedPayloadBytes) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "snapshot size limit is out of range");
	}
	if (config.maxJournalRecordBytes <= config.maxDocumentBytes) {
		return FreshResult::failure(
		    FreshStatus::InvalidArgument,
		    "journal record limit must exceed document limit"
		);
	}
	if (config.maxSnapshotBytes < config.maxDocumentBytes) {
		return FreshResult::failure(
		    FreshStatus::InvalidArgument,
		    "snapshot limit must be at least the document limit"
		);
	}
	return FreshResult::success("configuration valid");
}

FreshResult Fresh::init(const char *dbPath, const FreshConfig &config) {
	std::unique_ptr<FreshStorage> storage(
	    new (std::nothrow) FreshLittleFSStorage(FreshLittleFSConfig())
	);
	if (!storage) {
		return FreshResult::failure(
		    FreshStatus::OutOfMemory,
		    "failed to allocate default LittleFS storage"
		);
	}
	return initWithStorage(dbPath, config, std::move(storage));
}

FreshResult Fresh::init(
    const char *dbPath,
    const FreshConfig &config,
    std::unique_ptr<FreshStorage> storage
) {
	if (!storage) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "storage is required");
	}
	return initWithStorage(dbPath, config, std::move(storage));
}

FreshResult Fresh::initWithStorage(
    const char *dbPath,
    const FreshConfig &config,
    std::unique_ptr<FreshStorage> storage
) {
	if (dbPath == nullptr || *dbPath == '\0') {
		return FreshResult::failure(FreshStatus::InvalidArgument, "db path is required");
	}
	if (!storage) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "storage is required");
	}
	FreshResult configResult = validateConfig(config);
	if (!configResult) return configResult;
	if (config.memory.taskStack == Strata::Placement::RequireExternal &&
	    storage->syncTaskStackRequirement() == FreshTaskStackRequirement::Internal) {
		return FreshResult::failure(
		    FreshStatus::InvalidArgument,
		    "sync task requires external memory but storage requires an internal stack"
		);
	}

	FreshLock lock(*_mutex);
	if (!lock) {
		return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
	}
	if (_initialized || _syncTaskStarted || _storage ||
	    (_lifecycle != Lifecycle::Uninitialized && _lifecycle != Lifecycle::Stopped)) {
		return FreshResult::failure(FreshStatus::AlreadyInitialized, "database already initialized");
	}

	auto resetInitState = [this]() {
		if (_syncTask.valid()) _syncTask.reset();
		if (_storage) {
			_storage->setApplicationFileAcceptance(false);
			_storage->closeAllFiles(false);
			_storage->unmount();
			_storage.reset();
		}
		_models.clear();
		// Keep startup diagnostics inspectable after rollback. A new accepted
		// initialization attempt clears them before mounting storage.
		_rootPath.clear();
		_lifecycle = Lifecycle::Uninitialized;
		_stopping = false;
		_stopTask = false;
		_manifestDirty = false;
		_forceSyncRequested = false;
		_manifestEpoch = 0;
		_nextPendingSequence = 1;
		_databaseRevision = 1;
		_syncTaskStarted = false;
		_backup->buffer.reset();
		_backup->head = 0;
		_backup->tail = 0;
		_backup->used = 0;
		_backup->progress = 0;
		_backup->total = 0;
		_backup->lastProgressEvent = 0;
		_backup->requested = false;
		_backup->running = false;
		_backup->done = false;
		_backup->cancelled = false;
		_backup->state = FreshBackupState::NotRunning;
		_backup->result = FreshResult::failure(FreshStatus::BackupNotRunning, "backup not running");
	};

	_config = config;
	_diagnostics = FreshDiagnostics();
	_models.clear();
	_lifecycle = Lifecycle::Uninitialized;
	_stopping = false;
	_stopTask = false;
	_manifestDirty = false;
	_forceSyncRequested = false;
	_manifestEpoch = 0;
	_nextPendingSequence = 1;
	_databaseRevision = 1;
	(void)_syncTaskExited.tryTake();

	_storage = std::move(storage);
	FreshResult storageMounted = _storage->mount();
	if (!storageMounted) {
		resetInitState();
		return storageMounted;
	}
	_storage->setApplicationFileAcceptance(true);
	FreshStorageScope storageScope(_storage.get());

	const size_t backupBytes = std::max<size_t>(_config.backupBufferSize, 512);
	if (!_backup->buffer.allocate(
	        backupBytes,
	        _config.memory.allocation,
	        FreshAllocationCategory::BackupBuffer
	    )) {
		resetInitState();
		return FreshResult::failure(FreshStatus::OutOfMemory, "failed to allocate backup buffer");
	}
	_backup->head = 0;
	_backup->tail = 0;
	_backup->used = 0;
	_backup->progress = 0;
	_backup->total = 0;
	_backup->lastProgressEvent = 0;
	_backup->requested = false;
	_backup->running = false;
	_backup->done = false;
	_backup->cancelled = false;
	_backup->state = FreshBackupState::NotRunning;
	_backup->result = FreshResult::failure(FreshStatus::BackupNotRunning, "backup not running");

	_rootPath = dbPath;
	if (_rootPath.back() == '/' && _rootPath.size() > 1) _rootPath.pop_back();
	FreshResult protectedPath = _storage->setProtectedPath(_rootPath);
	if (!protectedPath) {
		resetInitState();
		return protectedPath;
	}

	FreshResult dirResult = ensureDir(_rootPath);
	if (!dirResult) {
		resetInitState();
		return dirResult;
	}
	dirResult = ensureDir(FreshJoinPath(_rootPath, "models"));
	if (!dirResult) {
		resetInitState();
		return dirResult;
	}

	FreshResult manifestResult = readManifest();
	if (!manifestResult) {
		resetInitState();
		return manifestResult;
	}

	auto &gc = _diagnostics.garbageCollection;
	if (_diagnostics.degradedModelCount > 0) {
		gc.message = "startup garbage collection skipped after degraded model load";
	} else {
		FreshResult collected = FreshCollectGarbageStorage(_rootPath, gc.result, gc.attempted);
		gc.degraded = !collected;
		gc.message = collected.message;
	}

	_initialized = true;
	_lifecycle = Lifecycle::Running;
	FreshResult taskResult = startSyncTask("failed to create sync task");
	if (!taskResult) {
		_initialized = false;
		resetInitState();
		return taskResult;
	}

	if (_diagnostics.degradedModelCount > 0) {
		return FreshResult::success(
		    hasQuarantinedModelsLocked() ? "database initialized with quarantined models"
		                                 : "database initialized with recovered models",
		    _diagnostics.degradedModelCount
		);
	}
	if (_diagnostics.garbageCollection.degraded) {
		return FreshResult::success(
		    "database initialized with garbage collection warning",
		    std::max<size_t>(1, _diagnostics.garbageCollection.result.failedDirectories)
		);
	}
	return FreshResult::success("database initialized");
}

FreshResult Fresh::deinit(const FreshDeinitOptions &options) {
	const uint32_t startedAt = millis();
	bool expired = false;
	TaskHandle_t handle = nullptr;
	bool taskStarted = false;
	bool performFinalSync = false;

	{
		FreshLock lock(*_mutex, FreshRemainingTicks(startedAt, options.timeoutMS, expired));
		if (expired || !lock) {
			return FreshResult::failure(FreshStatus::Timeout, "database deinit timed out acquiring database lock");
		}
		if (_lifecycle == Lifecycle::Formatting) {
			return FreshResult::failure(FreshStatus::Busy, "database format is in progress");
		}
		if ((!_initialized && !_syncTaskStarted) ||
		    _lifecycle == Lifecycle::Uninitialized || _lifecycle == Lifecycle::Stopped) {
			if (_storage) {
				FreshResult unmounted = _storage->unmount();
				if (!unmounted) return unmounted;
				_storage.reset();
			}
			return FreshResult::success("database not initialized");
		}
		if (_storage && _storage->applicationOpenFileCount() != 0) {
			return FreshResult::failure(
			    FreshStatus::Busy,
			    "storage still has open application files",
			    _storage->applicationOpenFileCount()
			);
		}
		if (_storage) _storage->setApplicationFileAcceptance(false);
		if (_lifecycle == Lifecycle::Running) {
			_stopping = true;
			if (options.sync) {
				_lifecycle = Lifecycle::FinalSync;
				performFinalSync = true;
			} else {
				_lifecycle = Lifecycle::StopRequested;
			}
		} else if (_lifecycle == Lifecycle::FinalSync) {
			_stopping = true;
			performFinalSync = true;
		}
		handle = _syncTask.handle();
		taskStarted = _syncTaskStarted;
	}

	{
		FreshLock backupLock(
		    _backup->mutex,
		    FreshRemainingTicks(startedAt, options.timeoutMS, expired)
		);
		if (expired || !backupLock) {
			return FreshResult::failure(FreshStatus::Timeout, "database deinit timed out cancelling backup");
		}
		_backup->requested = false;
		_backup->cancelled = true;
		if (!_backup->running) {
			_backup->state = FreshBackupState::Cancelled;
			_backup->result = FreshResult::failure(FreshStatus::Cancelled, "backup cancelled");
		}
	}

	if (performFinalSync) {
		FreshLock syncLock(
		    *_syncMutex,
		    FreshRemainingTicks(startedAt, options.timeoutMS, expired)
		);
		if (expired || !syncLock) {
			return FreshResult::failure(FreshStatus::Timeout, "database deinit timed out waiting for sync");
		}
		FreshResult finalSyncResult = syncDirty(true);
		if (!finalSyncResult) {
			FreshLock lock(*_mutex);
			_lifecycle = Lifecycle::Running;
			_stopping = false;
			if (_storage) _storage->setApplicationFileAcceptance(true);
			return finalSyncResult;
		}
		FreshRemainingTicks(startedAt, options.timeoutMS, expired);
		if (expired) {
			return FreshResult::failure(FreshStatus::Timeout, "database deinit deadline expired during final sync");
		}
	}

	{
		FreshLock lock(*_mutex, FreshRemainingTicks(startedAt, options.timeoutMS, expired));
		if (expired || !lock) {
			return FreshResult::failure(FreshStatus::Timeout, "database deinit timed out requesting stop");
		}
		if (_lifecycle == Lifecycle::FinalSync || _lifecycle == Lifecycle::Running ||
		    _lifecycle == Lifecycle::StopRequested) {
			_lifecycle = Lifecycle::StopRequested;
			_stopTask = true;
		}
		handle = _syncTask.handle();
		taskStarted = _syncTaskStarted;
	}
	if (handle != nullptr) xTaskNotifyGive(handle);

	if (taskStarted) {
		const TickType_t remaining = FreshRemainingTicks(startedAt, options.timeoutMS, expired);
		if (expired || !_syncTaskExited.take(remaining)) {
			FreshLock lock(*_mutex);
			_lifecycle = Lifecycle::WaitingForTaskExit;
			return FreshResult::failure(FreshStatus::Timeout, "database deinit timed out waiting for task exit");
		}
		_syncTask.reset();
	}

	if (_storage && _storage->internalOpenFileCount() != 0) {
		_storage->closeAllFiles(false);
	}
	FreshResult storageUnmounted = FreshResult::success("storage not configured");
	if (_storage) storageUnmounted = _storage->unmount();

	{
		FreshLock lock(*_mutex);
		if (!lock) {
			return FreshResult::failure(FreshStatus::InternalError, "failed to lock database during cleanup");
		}
		// Retained handles must stay invalid if this instance is reopened.
		for (auto &entry : _models) entry.second->dropped = true;
		_models.clear();
		_diagnostics = FreshDiagnostics();
		_onSync = nullptr;
		_onSyncDetailed = nullptr;
		_onEvent = nullptr;
		_onTimeGet = nullptr;
		_onBackupStart = nullptr;
		_onBackupProgress = nullptr;
		_onBackupEnd = nullptr;
		_onBackupError = nullptr;
		_forceSyncRequested = false;
		_manifestDirty = false;
		_manifestEpoch = 0;
		_nextPendingSequence = 1;
		_databaseRevision = 1;
		_initialized = false;
		_stopping = false;
		_stopTask = false;
		_syncTaskStarted = false;
		_rootPath.clear();
		_lifecycle = Lifecycle::Stopped;
		if (storageUnmounted) _storage.reset();
	}

	{
		FreshLock backupLock(_backup->mutex);
		_backup->buffer.reset();
		_backup->head = 0;
		_backup->tail = 0;
		_backup->used = 0;
		_backup->progress = 0;
		_backup->total = 0;
		_backup->lastProgressEvent = 0;
		_backup->requested = false;
		_backup->running = false;
		_backup->done = false;
		_backup->cancelled = false;
		_backup->state = FreshBackupState::NotRunning;
		_backup->result = FreshResult::failure(FreshStatus::BackupNotRunning, "backup not running");
	}

	if (!storageUnmounted) return storageUnmounted;
	return FreshResult::success("database deinitialized");
}

void Fresh::syncTaskThunk(void *arg) {
	static_cast<Fresh *>(arg)->syncLoop();
}

void Fresh::syncLoop() {
	BackgroundSync background;
	uint32_t retryStarted = 0;
	uint32_t retryDelayMs = 0;
	const uint32_t maxRetryDelayMs = std::max<uint32_t>(_config.syncIntervalMS, 60000U);
	while (true) {
		uint32_t waitMs = background.moreWork ? 1U : _config.syncIntervalMS;
		if (retryDelayMs != 0) {
			const uint32_t elapsedMs = static_cast<uint32_t>(millis()) - retryStarted;
			waitMs = retryDelayMs > elapsedMs ? retryDelayMs - elapsedMs : 1U;
		}
		ulTaskNotifyTake(pdTRUE, std::max<TickType_t>(1, pdMS_TO_TICKS(waitMs)));
		bool force = false;
		{
			FreshLock lock(*_mutex);
			if (_stopTask) break;
			force = _forceSyncRequested;
			_forceSyncRequested = false;
		}
		if (force || static_cast<uint32_t>(millis()) - retryStarted >= retryDelayMs) {
			const FreshResult result = syncDirty(force, &background);
			if (result || background.modelFailure) {
				retryDelayMs = 0;
			} else {
				retryStarted = static_cast<uint32_t>(millis());
				retryDelayMs = retryDelayMs == 0
				                   ? _config.syncIntervalMS
				                   : static_cast<uint32_t>(std::min<uint64_t>(
				                         2ULL * retryDelayMs, maxRetryDelayMs
				                     ));
			}
		}
		runBackupIfRequested();
		{
			FreshLock lock(*_mutex);
			if (_stopTask) break;
		}
	}

	(void)_syncTaskExited.give();
	vTaskSuspend(nullptr);
}

uint64_t Fresh::now() {
	FreshTimeCallback callback;
	{
		FreshLock lock(*_mutex);
		callback = _onTimeGet;
	}
	if (callback) return callback();
	time_t current = time(nullptr);
	if (current > 0) return static_cast<uint64_t>(current);
	return static_cast<uint64_t>(millis());
}

void Fresh::emitEvent(FreshEvent event) {
	FreshEventCallback callback;
	{
		FreshLock lock(*_mutex);
		callback = _onEvent;
	}
	if (callback) callback(event);
}

void Fresh::emitSync(const FreshResult &result, FreshSyncReport report) {
	FreshSyncCallback callback;
	FreshSyncDetailedCallback detailed;
	const FreshSyncReport *completedReport = &report;
	{
		FreshLock lock(*_mutex);
		if (lock) {
			_diagnostics.syncAttempts++;
			if (result) {
				_diagnostics.syncSuccesses++;
				_diagnostics.consecutiveSyncFailures = 0;
				_diagnostics.lastSuccessfulSyncMs = millis();
			} else {
				_diagnostics.syncFailures++;
				_diagnostics.consecutiveSyncFailures++;
				_diagnostics.lastSyncFailure = std::move(report);
				completedReport = &_diagnostics.lastSyncFailure;
			}
			callback = _onSync;
			detailed = _onSyncDetailed;
		}
	}
	// Hooks run without the database mutex. The sync completion barrier remains
	// held to preserve final-sync and shutdown ordering.
	if (callback) callback(result);
	if (detailed) detailed(*completedReport);
}

FreshStorageInfo Fresh::storageInfo() const {
	FreshStorageInfo result;
	storageInfo(result);
	return result;
}

FreshResult Fresh::storageInfo(FreshStorageInfo &result) const {
	FreshLock lock(*_mutex);
	if (!lock) {
		result = FreshStorageInfo();
		return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
	}
	if (!_storage) {
		result = FreshStorageInfo();
		return FreshResult::failure(FreshStatus::NotInitialized, "database storage is not initialized");
	}
	return _storage->readInfo(result);
}

FreshDiagnostics Fresh::diagnostics() const {
	FreshLock lock(*_mutex);
	FreshDiagnostics result = _diagnostics;
	result.syncTaskStackRegion =
	    _syncTask.valid() ? _syncTask.stackRegion() : result.syncTaskStackRegion;
	result.syncTaskStackHighWaterMarkBytes =
	    _syncTask.valid() ? _syncTask.stackHighWaterMarkBytes() : result.syncTaskStackHighWaterMarkBytes;
	result.backupBufferPlacement = _backup->buffer.placement();
	result.backupBufferRegion = _backup->buffer.region();
	return result;
}

void Fresh::onSync(FreshSyncCallback callback) {
	FreshLock lock(*_mutex);
	_onSync = callback;
}

void Fresh::onSyncDetailed(FreshSyncDetailedCallback callback) {
	FreshLock lock(*_mutex);
	_onSyncDetailed = callback;
}

void Fresh::onEvent(FreshEventCallback callback) {
	FreshLock lock(*_mutex);
	_onEvent = callback;
}

void Fresh::onTimeGet(FreshTimeCallback callback) {
	FreshLock lock(*_mutex);
	_onTimeGet = callback;
}

void Fresh::onBackupStart(FreshBackupCallback callback) {
	FreshLock lock(*_mutex);
	_onBackupStart = callback;
}

void Fresh::onBackupProgress(FreshBackupCallback callback) {
	FreshLock lock(*_mutex);
	_onBackupProgress = callback;
}

void Fresh::onBackupEnd(FreshBackupCallback callback) {
	FreshLock lock(*_mutex);
	_onBackupEnd = callback;
}

void Fresh::onBackupError(FreshBackupCallback callback) {
	FreshLock lock(*_mutex);
	_onBackupError = callback;
}

const char *Fresh::eventToString(FreshEventType type) const {
	switch (type) {
	case FreshEventType::ModelCreated: return "modelCreated";
	case FreshEventType::ModelDropped: return "modelDropped";
	case FreshEventType::ModelRenamed: return "modelRenamed";
	case FreshEventType::DocumentCreated: return "documentCreated";
	case FreshEventType::DocumentUpdated: return "documentUpdated";
	case FreshEventType::DocumentDeleted: return "documentDeleted";
	case FreshEventType::StreamAppended: return "streamAppended";
	case FreshEventType::SyncStarted: return "syncStarted";
	case FreshEventType::SyncFinished: return "syncFinished";
	case FreshEventType::BackupStarted: return "backupStarted";
	case FreshEventType::BackupFinished: return "backupFinished";
	case FreshEventType::BackupCancelled: return "backupCancelled";
	case FreshEventType::BackupError: return "backupError";
	}
	return "unknown";
}

const char *Fresh::backupErrorToString(FreshBackupError error) const {
	switch (error) {
	case FreshBackupError::None: return "none";
	case FreshBackupError::AlreadyRunning: return "already running";
	case FreshBackupError::NotRunning: return "not running";
	case FreshBackupError::Cancelled: return "cancelled";
	case FreshBackupError::SerializationFailed: return "serialization failed";
	case FreshBackupError::FileSystemError: return "file system error";
	case FreshBackupError::OutOfMemory: return "out of memory";
	}
	return "unknown";
}

const char *Fresh::backupStateToString(FreshBackupState state) const {
	switch (state) {
	case FreshBackupState::NotRunning: return "not running";
	case FreshBackupState::Queued: return "queued";
	case FreshBackupState::Running: return "running";
	case FreshBackupState::Finished: return "finished";
	case FreshBackupState::Cancelled: return "cancelled";
	case FreshBackupState::Error: return "error";
	}
	return "unknown";
}

const char *Fresh::loadStatusToString(FreshLoadStatus status) const {
	switch (status) {
	case FreshLoadStatus::LoadedOk: return "loaded ok";
	case FreshLoadStatus::LoadedWithRecoveredJournal: return "loaded with recovered journal";
	case FreshLoadStatus::LoadedWithCorruptSnapshot: return "loaded with corrupt snapshot";
	case FreshLoadStatus::LoadedWithCorruptJournal: return "loaded with corrupt journal";
	case FreshLoadStatus::FailedToLoad: return "failed to load";
	case FreshLoadStatus::Quarantined: return "quarantined";
	}
	return "unknown";
}

const char *Fresh::statusToString(FreshStatus status) const {
	switch (status) {
	case FreshStatus::Ok: return "ok";
	case FreshStatus::NotInitialized: return "not initialized";
	case FreshStatus::AlreadyInitialized: return "already initialized";
	case FreshStatus::InvalidArgument: return "invalid argument";
	case FreshStatus::FileSystemError: return "file system error";
	case FreshStatus::StorageUnavailable: return "storage unavailable";
	case FreshStatus::ModelExists: return "model exists";
	case FreshStatus::ModelNotFound: return "model not found";
	case FreshStatus::DocumentNotFound: return "document not found";
	case FreshStatus::InvalidModel: return "invalid model";
	case FreshStatus::ValidationFailed: return "validation failed";
	case FreshStatus::OutOfMemory: return "out of memory";
	case FreshStatus::UnsupportedOperation: return "unsupported operation";
	case FreshStatus::CorruptData: return "corrupt data";
	case FreshStatus::StorageFull: return "storage full";
	case FreshStatus::SizeLimitExceeded: return "size limit exceeded";
	case FreshStatus::Busy: return "busy";
	case FreshStatus::BackupNotRunning: return "backup not running";
	case FreshStatus::Cancelled: return "cancelled";
	case FreshStatus::Timeout: return "timeout";
	case FreshStatus::InternalError: return "internal error";
	}
	return "unknown";
}
