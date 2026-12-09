#include "Fresh.h"
#include "internal/FreshInternal.h"
#include "internal/FreshMemory.h"

#include "FreshFile.h"
#include "internal/FreshStorageContext.h"

#define File FreshFile
#define FreshFS FreshCurrentFileSystem()
#include <algorithm>
#include <cstring>
#include <limits>

#if defined(FRESH_TESTING)
#include <atomic>
#include "internal/FreshPersistenceTesting.h"

namespace {
std::atomic<bool> injectPersistedSizeMismatch{false};
std::atomic<bool> injectDurableVerificationFailure{false};
std::atomic<size_t> partialJournalWriteRecord{0};
std::atomic<bool> injectJournalSyncFailure{false};
std::atomic<size_t> journalSyncCount{0};
std::atomic<void (*)()> beforeCheckpoint{nullptr};
}

void FreshTestInjectPersistedSizeMismatch() {
	injectPersistedSizeMismatch.store(true);
}

void FreshTestInjectDurableVerificationFailure() {
	injectDurableVerificationFailure.store(true);
}

void FreshTestInjectPartialJournalWrite(std::size_t record) {
	partialJournalWriteRecord.store(record);
}

void FreshTestInjectJournalSyncFailure() {
	injectJournalSyncFailure.store(true);
}

std::size_t FreshTestJournalSyncCount() {
	return journalSyncCount.load();
}

void FreshTestBeforeCheckpoint(void (*callback)()) {
	beforeCheckpoint.store(callback);
}
#endif
#include <set>
#include <utility>

namespace {

constexpr size_t FreshBackgroundJournalRecords = 16;
constexpr size_t FreshBackgroundJournalBytes = 32 * 1024;
constexpr size_t FreshBackgroundYieldItems = 16;

void FreshPaceBackgroundSync(bool background, size_t &items) {
	if (background && ++items == FreshBackgroundYieldItems) {
		vTaskDelay(1);
		items = 0;
	}
}

struct FreshJournalSyncRecord {
	FreshJournalSyncRecord() = default;
	FreshJournalSyncRecord(const FreshJournalSyncRecord &) = delete;
	FreshJournalSyncRecord &operator=(const FreshJournalSyncRecord &) = delete;
	FreshJournalSyncRecord(FreshJournalSyncRecord &&) noexcept = default;
	FreshJournalSyncRecord &operator=(FreshJournalSyncRecord &&) noexcept = default;

	uint64_t sequence = 0;
	FreshJournalOp op = FreshJournalOp::Create;
	FreshBuffer payload;
};

struct FreshModelSyncBatch {
	FreshModelSyncBatch() : snapshot(&FreshJsonAllocator()) {
	}
	FreshModelSyncBatch(const FreshModelSyncBatch &) = delete;
	FreshModelSyncBatch &operator=(const FreshModelSyncBatch &) = delete;
	FreshModelSyncBatch(FreshModelSyncBatch &&) noexcept = default;
	FreshModelSyncBatch &operator=(FreshModelSyncBatch &&) noexcept = default;

	std::shared_ptr<void> state;
	std::string name;
	std::string storageId;
	std::string path;
	std::string journalPath;
	FreshModelType type = FreshModelType::General;
	bool dropped = false;
	uint32_t storageEpoch = 0;
	uint64_t checkpointSequence = 0;
	size_t maxSnapshotBytes = FreshMaxPersistedPayloadBytes;
	size_t snapshotRecordCount = 0;
	std::vector<FreshJournalSyncRecord> records;
	JsonDocument snapshot;
	size_t snapshotPayloadBytes = 0;
};

struct FreshModelSyncResult {
	FreshResult result = FreshResult::success("model synced");
	size_t recordsWritten = 0;
	size_t bytesWritten = 0;
	bool dropped = false;
};

std::string FreshSlotPath(const std::string &basePath, const char *fileBaseName, char slot) {
	std::string fileName = fileBaseName;
	fileName += ".";
	fileName.push_back(slot);
	fileName += ".msgpack";
	return FreshJoinPath(basePath, fileName);
}

FreshResult FreshAllocateBuffer(
    FreshBuffer &buffer,
    size_t size,
    const char *label,
    FreshAllocationCategory category = FreshAllocationCategory::General
) {
	if (!buffer.allocate(size, category)) {
		std::string message = "failed to allocate ";
		message += label != nullptr ? label : "buffer";
		return FreshResult::failure(FreshStatus::OutOfMemory, message.c_str());
	}
	return FreshResult::success();
}

FreshResult FreshSerializePayload(
    const JsonDocument &payload,
    FreshBuffer &bytes,
    const char *label,
    size_t expectedPayloadBytes,
    size_t *observedPayloadBytes
) {
	FreshResult valid = FreshValidateJsonDocument(payload, "persisted payload");
	if (!valid) {
		return valid;
	}
	size_t payloadBytes = measureMsgPack(payload);
#if defined(FRESH_TESTING)
	// Test the defensive boundary without mutating real persisted JSON.
	if (injectPersistedSizeMismatch.exchange(false)) ++payloadBytes;
#endif
	if (observedPayloadBytes != nullptr) *observedPayloadBytes = payloadBytes;
	if (expectedPayloadBytes != 0 && payloadBytes != expectedPayloadBytes) {
		return FreshResult::failure(
		    FreshStatus::InternalError,
		    "persisted payload size changed between preflight and serialization",
		    payloadBytes
		);
	}
	if (payloadBytes == 0) {
		return FreshResult::failure(FreshStatus::FileSystemError, label);
	}
	if (payloadBytes > FreshMaxPersistedPayloadBytes || payloadBytes > UINT32_MAX) {
		return FreshResult::failure(FreshStatus::SizeLimitExceeded, "persisted payload is too large");
	}
	FreshResult allocation = FreshAllocateBuffer(
	    bytes,
	    payloadBytes,
	    "persisted payload",
	    FreshAllocationCategory::DurableSlotPayload
	);
	if (!allocation) {
		return allocation;
	}
	const size_t written = serializeMsgPack(payload, bytes.data(), bytes.size());
	if (written != payloadBytes) {
		bytes.reset();
		return FreshResult::failure(FreshStatus::FileSystemError, label);
	}
	return FreshResult::success();
}

FreshResult FreshReadSlotFile(
    const std::string &path,
    JsonDocument &payload,
    uint64_t &generation,
    size_t maxPayloadBytes
) {
	File file = FreshFS.open(path.c_str(), "r");
	if (!file) {
		return FreshResult::failure(FreshStatus::FileSystemError, "failed to open durable slot");
	}

	uint32_t magic = 0;
	uint16_t version = 0;
	uint64_t slotGeneration = 0;
	uint32_t payloadSize = 0;
	uint32_t expectedChecksum = 0;
	const bool headerOk = FreshReadU32(file, magic) && FreshReadU16(file, version) &&
	                      FreshReadU64(file, slotGeneration) && FreshReadU32(file, payloadSize) &&
	                      FreshReadU32(file, expectedChecksum);
	if (!headerOk || magic != FreshSlotMagic || version != FreshSlotVersion || payloadSize == 0 ||
	    payloadSize > FreshMaxPersistedPayloadBytes || payloadSize > maxPayloadBytes ||
	    file.available() < static_cast<int>(payloadSize)) {
		file.close();
		return FreshResult::failure(FreshStatus::CorruptData, "invalid durable slot header");
	}

	FreshBuffer bytes;
	FreshResult allocation = FreshAllocateBuffer(
	    bytes,
	    payloadSize,
	    "durable slot payload",
	    FreshAllocationCategory::DurableSlotPayload
	);
	if (!allocation) {
		file.close();
		return allocation;
	}
	const int read = file.read(bytes.data(), bytes.size());
	file.close();
	if (read != static_cast<int>(bytes.size())) {
		return FreshResult::failure(FreshStatus::CorruptData, "truncated durable slot");
	}
	if (FreshChecksum(bytes.data(), bytes.size()) != expectedChecksum) {
		return FreshResult::failure(FreshStatus::CorruptData, "durable slot checksum mismatch");
	}

	JsonDocument decoded(&FreshJsonAllocator());
	DeserializationError error = deserializeMsgPack(decoded, bytes.data(), bytes.size());
	if (error || decoded.overflowed()) {
		return FreshResult::failure(
		    error == DeserializationError::NoMemory || decoded.overflowed()
		        ? FreshStatus::OutOfMemory
		        : FreshStatus::CorruptData,
		    "failed to decode durable slot"
		);
	}
	payload = std::move(decoded);
	generation = slotGeneration;
	return FreshResult::success("durable slot loaded");
}

FreshSlotReadResult readDurableSlot(
    const std::string &basePath,
    const char *fileBaseName,
    size_t maxPayloadBytes = FreshMaxPersistedPayloadBytes
) {
	FreshSlotReadResult result;
	const std::string slotPaths[] = {
	    FreshSlotPath(basePath, fileBaseName, 'a'),
	    FreshSlotPath(basePath, fileBaseName, 'b')
	};
	bool slotExists[] = {false, false};
	for (size_t index = 0; index < 2; ++index) {
		FreshResult existsResult = FreshFS.exists(slotPaths[index].c_str(), slotExists[index]);
		if (!existsResult) {
			result.missing = false;
			result.result = existsResult;
			return result;
		}
	}
	if (!slotExists[0] && !slotExists[1]) {
		result.missing = true;
		result.result = FreshResult::success("durable slot missing");
		return result;
	}

	FreshResult lastFailure = FreshResult::failure(FreshStatus::CorruptData, "no valid durable slot");
	for (size_t index = 0; index < 2; ++index) {
		if (!slotExists[index]) continue;
		const std::string &path = slotPaths[index];
		JsonDocument candidate(&FreshJsonAllocator());
		uint64_t candidateGeneration = 0;
		FreshResult readResult = FreshReadSlotFile(path, candidate, candidateGeneration, maxPayloadBytes);
		if (!readResult) {
			if (readResult.status == FreshStatus::OutOfMemory) {
				result.missing = false;
				result.result = readResult;
				return result;
			}
			lastFailure = readResult;
			result.hadCorruptSlot = true;
			continue;
		}
		if (!result.hadValidSlot || candidateGeneration > result.generation) {
			result.payload = std::move(candidate);
			result.generation = candidateGeneration;
		}
		result.hadValidSlot = true;
	}

	result.missing = false;
	if (!result.hadValidSlot) {
		result.result = lastFailure.status == FreshStatus::FileSystemError
		                    ? lastFailure
		                    : FreshResult::failure(FreshStatus::CorruptData, "no valid durable slot");
		return result;
	}
	result.result = FreshResult::success(
	    result.hadCorruptSlot ? "durable slot loaded with recovery" : "durable slot loaded"
	);
	return result;
}

FreshResult writeDurableSlot(
    const std::string &basePath,
    const char *fileBaseName,
    const JsonDocument &payload,
    uint64_t currentGeneration,
    size_t maxPayloadBytes,
    size_t expectedPayloadBytes,
    FreshSyncReport *report = nullptr,
    JsonDocument *verifiedPayload = nullptr,
    uint64_t *committedGeneration = nullptr
) {
	FreshBuffer bytes;
	FreshResult serializeResult = FreshSerializePayload(
	    payload,
	    bytes,
	    "failed to serialize durable slot",
	    expectedPayloadBytes,
	    report != nullptr ? &report->actualBytes : nullptr
	);
	if (!serializeResult) {
		return serializeResult;
	}
	if (bytes.size() > maxPayloadBytes) {
		return FreshResult::failure(FreshStatus::SizeLimitExceeded, "durable slot payload is too large");
	}

	const uint64_t nextGeneration = currentGeneration + 1;
	if (nextGeneration == 0) {
		return FreshResult::failure(FreshStatus::InternalError, "durable slot generation overflow");
	}
	const char targetSlot = nextGeneration % 2 == 0 ? 'a' : 'b';
	const std::string targetPath = FreshSlotPath(basePath, fileBaseName, targetSlot);
	File file = FreshFS.open(targetPath.c_str(), "w");
	if (!file) {
		return FreshResult::failure(FreshStatus::FileSystemError, "failed to open durable slot");
	}
	// Opening for writing can truncate the target slot before any bytes are written.
	if (report != nullptr) report->attemptedWrite = true;

	FreshWriteU32(file, FreshSlotMagic);
	FreshWriteU16(file, FreshSlotVersion);
	FreshWriteU64(file, nextGeneration);
	FreshWriteU32(file, static_cast<uint32_t>(bytes.size()));
	FreshWriteU32(file, FreshChecksum(bytes.data(), bytes.size()));
	const size_t written = file.write(bytes.data(), bytes.size());
	const bool writeFailed = file.getWriteError() != 0;
	FreshResult durabilityResult = file.syncAndClose();
	if (writeFailed || written != bytes.size()) {
		return FreshResult::failure(FreshStatus::FileSystemError, "failed to write durable slot");
	}
	if (!durabilityResult) return durabilityResult;

	if (report != nullptr) report->stage = FreshSyncStage::Verification;
#if defined(FRESH_TESTING)
	if (injectDurableVerificationFailure.exchange(false)) {
		return FreshResult::failure(FreshStatus::FileSystemError, "injected durable slot verification failure");
	}
#endif
	JsonDocument verified(&FreshJsonAllocator());
	uint64_t verifiedGeneration = 0;
	FreshResult verifyResult = FreshReadSlotFile(targetPath, verified, verifiedGeneration, maxPayloadBytes);
	if (!verifyResult) {
		return verifyResult;
	}
	if (verifiedGeneration != nextGeneration) {
		return FreshResult::failure(FreshStatus::FileSystemError, "failed to verify durable slot");
	}
	if (verifiedPayload != nullptr) {
		*verifiedPayload = std::move(verified);
	}
	if (committedGeneration != nullptr) {
		*committedGeneration = nextGeneration;
	}
	return FreshResult::success("durable slot written");
}

FreshResult FreshValidateManifestPayload(const JsonDocument &payload) {
	if ((payload["version"] | 0U) != FreshManifestVersion ||
	    !payload["modelCount"].is<uint64_t>() ||
	    !payload["models"].is<JsonArrayConst>()) {
		return FreshResult::failure(FreshStatus::CorruptData, "unsupported or corrupt manifest payload");
	}
	const uint64_t declaredCount = payload["modelCount"].as<uint64_t>();
	const size_t actualCount = payload["models"].as<JsonArrayConst>().size();
	if (declaredCount > SIZE_MAX || static_cast<size_t>(declaredCount) != actualCount) {
		return FreshResult::failure(FreshStatus::CorruptData, "manifest model count mismatch");
	}
	return FreshResult::success();
}

FreshResult FreshValidateSnapshotPayload(
    const JsonDocument &payload,
    const std::string &storageId,
    FreshModelType type,
    uint64_t checkpointSequence,
    size_t expectedRecordCount
) {
	const char *snapshotStorageId = payload["storageId"] | "";
	const char *snapshotType = payload["type"] | "";
	if ((payload["version"] | 0U) != FreshSnapshotVersion ||
	    storageId != snapshotStorageId ||
	    strcmp(snapshotType, FreshModelTypeToString(type)) != 0 ||
	    !payload["appliedThroughSequence"].is<uint64_t>() ||
	    payload["appliedThroughSequence"].as<uint64_t>() != checkpointSequence ||
	    !payload["recordCount"].is<uint64_t>()) {
		return FreshResult::failure(FreshStatus::CorruptData, "invalid snapshot payload");
	}
	const char *arrayName = type == FreshModelType::Stream ? "entries" : "docs";
	if (!payload[arrayName].is<JsonArrayConst>()) {
		return FreshResult::failure(FreshStatus::CorruptData, "snapshot records are missing");
	}
	const uint64_t declaredCount = payload["recordCount"].as<uint64_t>();
	const size_t actualCount = payload[arrayName].as<JsonArrayConst>().size();
	if (declaredCount > SIZE_MAX || static_cast<size_t>(declaredCount) != actualCount ||
	    actualCount != expectedRecordCount) {
		return FreshResult::failure(FreshStatus::CorruptData, "snapshot record count mismatch");
	}
	return FreshResult::success();
}

template <typename Model>
void FreshCaptureSnapshotDocuments(const Model &state, std::vector<FreshDocument> &documents) {
	if (state.type == FreshModelType::Stream) {
		documents.assign(state.streamEntries.begin(), state.streamEntries.end());
	} else {
		documents.reserve(state.docs.size());
		for (const auto &entry : state.docs) documents.push_back(entry.second);
	}
}

FreshResult FreshBuildSnapshot(
    FreshModelSyncBatch &batch, const std::vector<FreshDocument> &documents,
    FreshSyncReport &report, bool background
) {
#if defined(FRESH_TESTING)
	if (auto callback = beforeCheckpoint.exchange(nullptr)) callback();
#endif
	batch.snapshotRecordCount = documents.size();
	JsonDocument snapshot(&FreshJsonAllocator());
	FreshResult result = FreshJsonSet(snapshot["version"], FreshSnapshotVersion, snapshot, "snapshot version");
	if (!result) return result;
	result = FreshJsonSet(snapshot["storageId"], batch.storageId, snapshot, "snapshot storage id");
	if (!result) return result;
	result = FreshJsonSet(snapshot["type"], FreshModelTypeToString(batch.type), snapshot, "snapshot type");
	if (!result) return result;
	result = FreshJsonSet(snapshot["appliedThroughSequence"], batch.checkpointSequence, snapshot, "snapshot sequence");
	if (!result) return result;
	result = FreshJsonSet(snapshot["recordCount"], batch.snapshotRecordCount, snapshot, "snapshot count");
	if (!result) return result;

	JsonArray rows;
	const char *arrayName = batch.type == FreshModelType::Stream ? "entries" : "docs";
	result = FreshJsonCreateArray(snapshot[arrayName], snapshot, rows, "snapshot records");
	if (!result) return result;
	size_t preparedItems = 0;
	size_t documentBytes = 0;
	for (const FreshDocument &doc : documents) {
		FreshPaceBackgroundSync(background, preparedItems);
		documentBytes += measureMsgPack(*doc);
		if (documentBytes > batch.maxSnapshotBytes) {
			report.actualBytes = documentBytes;
			return FreshResult::failure(
			    FreshStatus::SizeLimitExceeded, "snapshot size limit exceeded", documentBytes
			);
		}
		result = FreshJsonAdd(rows, doc.as<JsonVariantConst>(), snapshot, "snapshot record");
		if (!result) return result;
	}
	result = FreshValidateSnapshotPayload(
	    snapshot, batch.storageId, batch.type, batch.checkpointSequence, batch.snapshotRecordCount
	);
	if (!result) return result;
	batch.snapshotPayloadBytes = measureMsgPack(snapshot);
	report.expectedBytes = report.actualBytes = batch.snapshotPayloadBytes;
	if (batch.snapshotPayloadBytes > batch.maxSnapshotBytes) {
		return FreshResult::failure(
		    FreshStatus::SizeLimitExceeded, "snapshot size limit exceeded", batch.snapshotPayloadBytes
		);
	}
	batch.snapshot = std::move(snapshot);
	return FreshResult::success();
}

FreshResult FreshBuildSyncManifest(const std::vector<FreshModelSyncBatch> &models, JsonDocument &manifest) {
	const size_t count = std::count_if(models.begin(), models.end(), [](const auto &model) {
		return !model.dropped;
	});
	FreshResult result = FreshJsonSet(manifest["version"], FreshManifestVersion, manifest, "manifest version");
	if (!result) return result;
	result = FreshJsonSet(manifest["modelCount"], count, manifest, "manifest count");
	if (!result) return result;
	JsonArray rows;
	result = FreshJsonCreateArray(manifest["models"], manifest, rows, "manifest models");
	if (!result) return result;
	for (const FreshModelSyncBatch &model : models) {
		if (model.dropped) continue;
		JsonObject row;
		result = FreshJsonAddObject(rows, manifest, row, "manifest model");
		if (!result) return result;
		result = FreshJsonSet(row["name"], model.name, manifest, "manifest model name");
		if (!result) return result;
		result = FreshJsonSet(row["storageId"], model.storageId, manifest, "manifest storage id");
		if (!result) return result;
		result = FreshJsonSet(row["type"], FreshModelTypeToString(model.type), manifest, "manifest model type");
		if (!result) return result;
	}
	return FreshValidateManifestPayload(manifest);
}

FreshResult FreshWriteJournalRecord(File &file, const FreshJournalSyncRecord &record) {
	FreshWriteU32(file, FreshJournalMagic);
	FreshWriteU16(file, FreshJournalVersion);
	file.write(static_cast<uint8_t>(record.op));
	file.write(static_cast<uint8_t>(0));
	FreshWriteU32(file, static_cast<uint32_t>(record.payload.size()));
	FreshWriteU32(file, FreshChecksum(record.payload.data(), record.payload.size()));
	if (file.write(record.payload.data(), record.payload.size()) != record.payload.size() ||
	    file.getWriteError() != 0) {
		return FreshResult::failure(FreshStatus::FileSystemError, "failed to write journal");
	}
	return FreshResult::success("journal record written");
}

FreshResult FreshWriteSnapshotBatch(
    const FreshModelSyncBatch &batch,
    bool &snapshotWritten,
    FreshSyncReport &report
) {
	snapshotWritten = false;
	bool directoryExists = false;
	FreshResult existsResult = FreshFS.exists(batch.path.c_str(), directoryExists);
	if (!existsResult) return existsResult;
	if (!directoryExists && !FreshFS.mkdir(batch.path.c_str())) {
		return FreshResult::failure(FreshStatus::FileSystemError, "failed to create model directory");
	}

	FreshSlotReadResult slot = readDurableSlot(batch.path, FreshSnapshotFile, batch.maxSnapshotBytes);
	if (!slot.result) {
		return slot.result;
	}
	JsonDocument verified(&FreshJsonAllocator());
	FreshResult writeResult = writeDurableSlot(
	    batch.path,
	    FreshSnapshotFile,
	    batch.snapshot,
	    slot.generation,
	    batch.maxSnapshotBytes,
	    batch.snapshotPayloadBytes,
	    &report,
	    &verified
	);
	if (!writeResult) {
		return writeResult;
	}
	FreshResult semanticResult = FreshValidateSnapshotPayload(
	    verified,
	    batch.storageId,
	    batch.type,
	    batch.checkpointSequence,
	    batch.snapshotRecordCount
	);
	if (!semanticResult) {
		return semanticResult;
	}
	snapshotWritten = true;

	report.stage = FreshSyncStage::Cleanup;
	report.payload = FreshSyncPayload::Journal;
	report.expectedBytes = 0;
	report.actualBytes = 0;
	report.limitBytes = 0;
	report.attemptedWrite = false;
	bool journalExists = false;
	FreshResult journalExistsResult = FreshFS.exists(batch.journalPath.c_str(), journalExists);
	if (!journalExistsResult) return journalExistsResult;
	if (journalExists) {
		report.attemptedWrite = true;
		if (!FreshFS.remove(batch.journalPath.c_str())) {
			return FreshResult::failure(FreshStatus::FileSystemError, "snapshot written but journal cleanup failed");
		}
	}
	return FreshResult::success("snapshot written");
}

FreshModelSyncResult FreshWriteJournalPage(
    const FreshModelSyncBatch &batch,
    FreshSyncReport &report,
    size_t maxJournalRecordBytes
) {
	FreshModelSyncResult result;
	report.stage = FreshSyncStage::JournalWrite;
	report.payload = FreshSyncPayload::Journal;
	report.modelName = batch.name;
	report.limitBytes = maxJournalRecordBytes;
	report.attemptedWrite = false;

	bool directoryExists = false;
	result.result = FreshFS.exists(batch.path.c_str(), directoryExists);
	if (!result.result) return result;
	if (!directoryExists && !FreshFS.mkdir(batch.path.c_str())) {
		result.result = FreshResult::failure(FreshStatus::FileSystemError, "failed to create model directory");
		return result;
	}

	File file = FreshFS.open(batch.journalPath.c_str(), "a");
	if (!file) {
		result.result = FreshResult::failure(FreshStatus::FileSystemError, "failed to open journal");
		return result;
	}

	size_t payloadBytes = 0;
#if defined(FRESH_TESTING)
	const size_t interruptedRecord = partialJournalWriteRecord.exchange(0);
	size_t recordNumber = 0;
#endif
	for (const FreshJournalSyncRecord &record : batch.records) {
		report.expectedBytes = record.payload.size();
		report.actualBytes = record.payload.size();
		report.attemptedWrite = true;
#if defined(FRESH_TESTING)
		if (++recordNumber == interruptedRecord) {
			FreshWriteU32(file, FreshJournalMagic);
			result.result = FreshResult::failure(FreshStatus::FileSystemError, "injected partial journal write");
			return result;
		}
#endif
		result.result = FreshWriteJournalRecord(file, record);
		if (!result.result) return result;
		payloadBytes += record.payload.size();
	}

	report.expectedBytes = report.actualBytes = payloadBytes;
	report.limitBytes = 0;
	result.result = file.syncAndClose();
#if defined(FRESH_TESTING)
	journalSyncCount.fetch_add(1);
	if (injectJournalSyncFailure.exchange(false)) {
		result.result = FreshResult::failure(FreshStatus::FileSystemError, "injected journal sync failure");
	}
#endif
	// A failed append or flush may have reached disk in part. Let the caller
	// repair from live state before appending again and retire none of this page.
	if (result.result) {
		result.recordsWritten = batch.records.size();
		result.bytesWritten = payloadBytes;
	}
	return result;
}

FreshModelSyncResult FreshDeleteModelBatch(const FreshModelSyncBatch &batch, FreshSyncReport &report) {
	FreshModelSyncResult result;
	report.attemptedWrite = true;
	FreshFS.remove(batch.journalPath.c_str());
	FreshFS.remove(FreshSlotPath(batch.path, FreshSnapshotFile, 'a').c_str());
	FreshFS.remove(FreshSlotPath(batch.path, FreshSnapshotFile, 'b').c_str());
	bool directoryExists = false;
	FreshResult existsResult = FreshFS.exists(batch.path.c_str(), directoryExists);
	if (!existsResult) {
		result.result = existsResult;
		return result;
	}
	if (directoryExists && !FreshFS.rmdir(batch.path.c_str())) {
		result.result = FreshResult::failure(FreshStatus::FileSystemError, "failed to remove model directory");
		return result;
	}
	result.dropped = true;
	result.result = FreshResult::success("model dropped");
	return result;
}

FreshResult FreshLoadResult(FreshLoadStatus status, const char *message) {
	FreshResult result = FreshResult::success(message);
	result.affectedCount = static_cast<size_t>(status);
	return result;
}

FreshLoadStatus FreshLoadStatusFromResult(const FreshResult &result) {
	return static_cast<FreshLoadStatus>(result.affectedCount);
}

bool FreshShouldCheckpointRecords(uint32_t previous, size_t added, uint32_t threshold) {
	if (threshold == 0) {
		return true;
	}
	return previous >= threshold || added >= static_cast<size_t>(threshold - previous);
}

bool FreshShouldCheckpointBytes(size_t previous, size_t added, size_t threshold) {
	if (threshold == 0) {
		return true;
	}
	return previous >= threshold || added >= threshold - previous;
}

} // namespace

std::string Fresh::modelPath(const std::string &storageId) const {
	return FreshJoinPath(FreshJoinPath(_rootPath, "models"), storageId);
}

std::string Fresh::modelFile(const std::string &storageId, const char *fileName) const {
	return FreshJoinPath(modelPath(storageId), fileName);
}

FreshResult Fresh::allocateUniqueStorageId(
    const std::set<std::string> &reservedStorageIds,
    std::string &storageId
) const {
	storageId.clear();
	constexpr size_t MaxStorageIdAttempts = 64;
	for (size_t attempt = 0; attempt < MaxStorageIdAttempts; ++attempt) {
		std::string candidate = FreshMakeId();
		if (candidate.empty() || reservedStorageIds.find(candidate) != reservedStorageIds.end()) {
			continue;
		}

		bool pathExists = false;
		FreshResult existsResult = FreshFS.exists(modelPath(candidate).c_str(), pathExists);
		if (!existsResult) return existsResult;
		if (!pathExists) {
			storageId = std::move(candidate);
			return FreshResult::success("unique model storage id allocated");
		}
	}

	return FreshResult::failure(
	    FreshStatus::InternalError,
	    "failed to allocate unique model storage id"
	);
}

FreshResult Fresh::ensureDir(const std::string &path) {
	bool exists = false;
	FreshResult existsResult = FreshFS.exists(path.c_str(), exists);
	if (!existsResult) return existsResult;
	if (exists) return FreshResult::success();
	if (!FreshFS.mkdir(path.c_str())) {
		return FreshResult::failure(FreshStatus::FileSystemError, "failed to create directory");
	}
	return FreshResult::success();
}

FreshResult Fresh::checkFreeSpace(size_t requiredBytes) const {
	FreshStorage *storage = FreshCurrentStorage();
	if (storage == nullptr) {
		return FreshResult::failure(FreshStatus::StorageUnavailable, "storage is unavailable");
	}
	FreshStorageInfo info;
	FreshResult infoResult = storage->readInfo(info);
	if (!infoResult) return infoResult;
	const uint64_t freeBytes = info.freeBytes;
	if (freeBytes < _config.minFreeBytes || freeBytes - _config.minFreeBytes < requiredBytes) {
		return FreshResult::failure(FreshStatus::StorageFull, "not enough storage space");
	}
	return FreshResult::success();
}

FreshResult Fresh::checkPayloadSize(size_t payloadBytes, size_t limit, const char *label) const {
	if (payloadBytes == 0 || payloadBytes > FreshMaxPersistedPayloadBytes || payloadBytes > UINT32_MAX ||
	    (limit > 0 && payloadBytes > limit)) {
		std::string message = label != nullptr ? label : "payload";
		message += payloadBytes == 0 ? " is empty" : " size limit exceeded";
		return FreshResult::failure(
		    payloadBytes == 0 ? FreshStatus::InternalError : FreshStatus::SizeLimitExceeded,
		    message.c_str(),
		    payloadBytes
		);
	}
	return FreshResult::success();
}

FreshResult Fresh::readManifest() {
	FreshSlotReadResult manifestSlot = readDurableSlot(
	    _rootPath,
	    FreshManifestFile,
	    FreshMaxPersistedPayloadBytes
	);
	if (!manifestSlot.result) {
		return manifestSlot.result;
	}
	if (manifestSlot.missing) {
		return FreshResult::success("manifest not found");
	}
	FreshResult manifestValid = FreshValidateManifestPayload(manifestSlot.payload);
	if (!manifestValid) {
		return manifestValid;
	}

	JsonArrayConst modelsArray = manifestSlot.payload["models"].as<JsonArrayConst>();
	std::set<std::string> storageIds;
	size_t failedCount = 0;
	size_t firstFailedIndex = 0;
	for (JsonObjectConst modelObject : modelsArray) {
		const char *name = modelObject["name"] | "";
		const char *storageId = modelObject["storageId"] | "";
		const char *type = modelObject["type"] | "general";
		if (!FreshIsValidName(name) || !FreshIsValidName(storageId) ||
		    (strcmp(type, "general") != 0 && strcmp(type, "stream") != 0)) {
			return FreshResult::failure(FreshStatus::CorruptData, "manifest contains invalid model metadata");
		}
		if (_models.find(name) != _models.end() || !storageIds.insert(storageId).second) {
			return FreshResult::failure(FreshStatus::CorruptData, "manifest contains duplicate model metadata");
		}
		auto state = std::make_shared<FreshModel::State>(_config.memory.allocation);
		state->name = name;
		state->storageId = storageId;
		state->type = FreshModelTypeFromString(type);
		_models[state->name] = state;
		FreshModelLoadInfo info;
		info.modelName = state->name;
		info.modelType = state->type;
		info.storageId = state->storageId;
		FreshResult loadResult = loadModel(state, info);
		FreshLoadStatus loadStatus = loadResult ? FreshLoadStatusFromResult(loadResult)
		                                       : FreshLoadStatus::FailedToLoad;
		info.status = loadStatus;
		info.degraded = loadStatus != FreshLoadStatus::LoadedOk;
		info.message = loadResult.message;
		if (info.degraded) {
			_diagnostics.degradedModelCount++;
		}
		if (!loadResult || loadStatus == FreshLoadStatus::FailedToLoad) {
			if (failedCount == 0) firstFailedIndex = _diagnostics.modelLoads.size();
			failedCount++;
		}
		_diagnostics.modelLoads.push_back(std::move(info));
	}

	if (failedCount != 0) {
		// Keep the returned message actionable even for callers that only log
		// init().message. Full results for every model remain in diagnostics().
		const auto &first = _diagnostics.modelLoads[firstFailedIndex];
		std::string message = "failed to load " + std::to_string(failedCount) +
		    " model(s); first: '" + first.modelName + "' (storage ID: " + first.storageId +
		    "); snapshot [" + statusToString(first.snapshotStatus) + "]: " +
		    first.snapshotMessage + "; journal [" + statusToString(first.journalStatus) +
		    "]: " + first.journalMessage;
		return FreshResult::failure(FreshStatus::CorruptData, message.c_str());
	}
	if (_diagnostics.degradedModelCount > 0) {
		return FreshResult::success("manifest loaded with recovered models", _diagnostics.degradedModelCount);
	}
	if (manifestSlot.hadCorruptSlot) {
		return FreshResult::success("manifest loaded with recovered slot");
	}
	return FreshResult::success();
}

FreshResult Fresh::writeManifest(
    const JsonDocument &manifest,
    size_t expectedPayloadBytes,
    FreshSyncReport *report
) {
	FreshResult valid = FreshValidateManifestPayload(manifest);
	if (!valid) {
		return valid;
	}
	FreshResult dirResult = ensureDir(_rootPath);
	if (!dirResult) {
		return dirResult;
	}
	const size_t payloadBytes = measureMsgPack(manifest);
	if (report != nullptr) report->actualBytes = payloadBytes;
	if (expectedPayloadBytes != 0 && payloadBytes != expectedPayloadBytes) {
		return FreshResult::failure(
		    FreshStatus::InternalError,
		    "manifest size changed between preflight and write",
		    payloadBytes
		);
	}
	FreshResult sizeResult = checkPayloadSize(payloadBytes, FreshMaxPersistedPayloadBytes, "manifest");
	if (!sizeResult) {
		return sizeResult;
	}

	FreshSlotReadResult slot = readDurableSlot(
	    _rootPath,
	    FreshManifestFile,
	    FreshMaxPersistedPayloadBytes
	);
	if (!slot.result) {
		return slot.result;
	}
	JsonDocument verified(&FreshJsonAllocator());
	FreshResult writeResult = writeDurableSlot(
	    _rootPath,
	    FreshManifestFile,
	    manifest,
	    slot.generation,
	    FreshMaxPersistedPayloadBytes,
	    payloadBytes,
	    report,
	    &verified
	);
	if (!writeResult) {
		return writeResult;
	}
	valid = FreshValidateManifestPayload(verified);
	if (!valid) {
		return valid;
	}
	return FreshResult::success("manifest written");
}

FreshResult Fresh::applyRecord(
    const std::shared_ptr<FreshModel::State> &state,
    const FreshPendingRecord &record
) {
	if (state->type == FreshModelType::Stream) {
		if (record.op == FreshJournalOp::Append) {
			state->streamEntries.push_back(record.doc);
			while (record.maxEntries > 0 && state->streamEntries.size() > record.maxEntries) {
				state->streamEntries.pop_front();
			}
			state->lastSequence = record.sequence;
			return FreshResult::success();
		}
		return FreshResult::failure(FreshStatus::CorruptData, "invalid stream journal operation");
	}
	if (record.op != FreshJournalOp::Create && record.op != FreshJournalOp::Update &&
	    record.op != FreshJournalOp::Delete) {
		return FreshResult::failure(FreshStatus::CorruptData, "invalid document journal operation");
	}
	if (record.id.empty()) {
		return FreshResult::failure(FreshStatus::CorruptData, "journal document id is missing");
	}

	if (record.op == FreshJournalOp::Delete) {
		state->docs.erase(record.id);
		state->lastSequence = record.sequence;
		return FreshResult::success();
	}

	state->docs[record.id] = record.doc;
	state->lastSequence = record.sequence;
	return FreshResult::success();
}

FreshResult Fresh::loadSnapshot(const std::shared_ptr<FreshModel::State> &state, bool advanceSequence) {
	FreshSlotReadResult snapshotSlot = readDurableSlot(
	    modelPath(state->storageId),
	    FreshSnapshotFile,
	    _config.maxSnapshotBytes
	);
	if (!snapshotSlot.result) {
		state->degraded = true;
		return snapshotSlot.result;
	}
	if (snapshotSlot.missing) {
		return FreshLoadResult(FreshLoadStatus::LoadedOk, "snapshot not found");
	}
	if (!snapshotSlot.payload["appliedThroughSequence"].is<uint64_t>() ||
	    !snapshotSlot.payload["recordCount"].is<uint64_t>()) {
		state->degraded = true;
		return FreshResult::failure(FreshStatus::CorruptData, "invalid snapshot payload");
	}
	const uint64_t checkpointSequence = snapshotSlot.payload["appliedThroughSequence"].as<uint64_t>();
	const uint64_t declaredRecordCount = snapshotSlot.payload["recordCount"].as<uint64_t>();
	if (checkpointSequence == UINT64_MAX || declaredRecordCount > SIZE_MAX) {
		state->degraded = true;
		return FreshResult::failure(FreshStatus::CorruptData, "invalid snapshot counters");
	}
	FreshResult semanticResult = FreshValidateSnapshotPayload(
	    snapshotSlot.payload,
	    state->storageId,
	    state->type,
	    checkpointSequence,
	    static_cast<size_t>(declaredRecordCount)
	);
	if (!semanticResult) {
		state->degraded = true;
		return semanticResult;
	}

	// Match the live index so installing the snapshot can transfer the nodes.
	FreshModel::State::RecordIndex loadedDocs(state->docs.get_allocator());
	std::deque<FreshDocument> loadedStreamEntries;
	if (state->type == FreshModelType::Stream) {
		for (JsonVariantConst entry : snapshotSlot.payload["entries"].as<JsonArrayConst>()) {
			JsonDocument copy;
			FreshResult cloneResult = FreshCloneJson(copy, entry, "snapshot stream entry");
			if (!cloneResult) {
				state->degraded = true;
				return cloneResult;
			}
			FreshDocument record;
			cloneResult = record.assign(std::move(copy), _config.memory.allocation);
			if (!cloneResult) return cloneResult;
			loadedStreamEntries.push_back(std::move(record));
		}
	} else {
		for (JsonVariantConst entry : snapshotSlot.payload["docs"].as<JsonArrayConst>()) {
			JsonDocument copy;
			FreshResult cloneResult = FreshCloneJson(copy, entry, "snapshot document");
			if (!cloneResult) {
				state->degraded = true;
				return cloneResult;
			}
			const char *id = copy["_id"] | "";
			if (*id == '\0' || loadedDocs.find(id) != loadedDocs.end()) {
				state->degraded = true;
				return FreshResult::failure(FreshStatus::CorruptData, "snapshot contains invalid document id");
			}
			FreshDocument record;
			cloneResult = record.assign(std::move(copy), _config.memory.allocation);
			if (!cloneResult) return cloneResult;
			loadedDocs.emplace(id, std::move(record));
		}
	}

	state->docs = std::move(loadedDocs);
	state->streamEntries = std::move(loadedStreamEntries);
	state->checkpointSequence = checkpointSequence;
	state->lastSequence = checkpointSequence;
	if (advanceSequence) _nextPendingSequence = std::max(_nextPendingSequence, checkpointSequence + 1);
	if (snapshotSlot.hadCorruptSlot) {
		state->degraded = true;
		return FreshLoadResult(FreshLoadStatus::LoadedWithCorruptSnapshot, "snapshot loaded with recovery");
	}
	return FreshLoadResult(FreshLoadStatus::LoadedOk, "snapshot loaded");
}

FreshResult Fresh::loadJournal(const std::shared_ptr<FreshModel::State> &state, bool advanceSequence) {
	const std::string path = modelFile(state->storageId, FreshJournalFile);
	bool journalExists = false;
	FreshResult existsResult = FreshFS.exists(path.c_str(), journalExists);
	if (!existsResult) return existsResult;
	if (!journalExists) {
		return FreshLoadResult(FreshLoadStatus::LoadedOk, "journal not found");
	}

	File file = FreshFS.open(path.c_str(), "r");
	if (!file) {
		state->degraded = true;
		return FreshResult::failure(FreshStatus::FileSystemError, "failed to open journal");
	}

	bool journalRecovered = false;
	bool journalCleanupNeeded = false;
	constexpr size_t replayRecordYieldBudget = 32;
	constexpr uint32_t replayTimeYieldBudgetMS = 10;
	uint32_t lastReplayYieldAt = millis();
	size_t replayRecordsSinceYield = 0;
	auto cooperativeReplayYield = [&](bool recordCompleted) {
		if (recordCompleted) replayRecordsSinceYield++;
		const uint32_t now = millis();
		if (replayRecordsSinceYield < replayRecordYieldBudget &&
		    static_cast<uint32_t>(now - lastReplayYieldAt) < replayTimeYieldBudgetMS) {
			return;
		}
		delay(1);
		lastReplayYieldAt = millis();
		replayRecordsSinceYield = 0;
	};
	while (file.available() > 0) {
		cooperativeReplayYield(false);
		uint32_t magic = 0;
		uint16_t version = 0;
		uint8_t opByte = 0;
		uint8_t reserved = 0;
		uint32_t payloadSize = 0;
		uint32_t expectedChecksum = 0;
		if (!FreshReadU32(file, magic) || !FreshReadU16(file, version)) {
			state->degraded = true;
			journalRecovered = true;
			break;
		}
		if (file.available() < 10) {
			state->degraded = true;
			journalRecovered = true;
			break;
		}
		opByte = file.read();
		reserved = file.read();
		(void)reserved;
		if (!FreshReadU32(file, payloadSize) || !FreshReadU32(file, expectedChecksum)) {
			state->degraded = true;
			journalRecovered = true;
			break;
		}
		if (version != FreshJournalVersion) {
			state->degraded = true;
			file.close();
			return FreshResult::failure(FreshStatus::CorruptData, "unsupported journal version");
		}
		if (magic != FreshJournalMagic || payloadSize == 0 ||
		    payloadSize > FreshMaxPersistedPayloadBytes ||
		    payloadSize > _config.maxJournalRecordBytes) {
			state->degraded = true;
			journalRecovered = true;
			break;
		}
		if (file.available() < static_cast<int>(payloadSize)) {
			state->degraded = true;
			journalRecovered = true;
			break;
		}

		FreshBuffer payload;
		FreshResult allocation = FreshAllocateBuffer(
		    payload,
		    payloadSize,
		    "journal payload",
		    FreshAllocationCategory::JournalPayload
		);
		if (!allocation) {
			file.close();
			return allocation;
		}
		if (file.read(payload.data(), payloadSize) != static_cast<int>(payloadSize)) {
			state->degraded = true;
			journalRecovered = true;
			break;
		}
		cooperativeReplayYield(false);
		if (FreshChecksum(payload.data(), payload.size()) != expectedChecksum) {
			state->degraded = true;
			journalRecovered = true;
			break;
		}

		JsonDocument recordDoc(&FreshJsonAllocator());
		DeserializationError error = deserializeMsgPack(recordDoc, payload.data(), payload.size());
		if (error || recordDoc.overflowed()) {
			if (error == DeserializationError::NoMemory || recordDoc.overflowed()) {
				file.close();
				return FreshResult::failure(FreshStatus::OutOfMemory, "failed to decode journal record");
			}
			state->degraded = true;
			journalRecovered = true;
			break;
		}

		FreshPendingRecord record;
		if (!FreshParseJournalOp(opByte, record.op)) {
			state->degraded = true;
			journalRecovered = true;
			break;
		}
		const char *payloadOp = recordDoc["op"] | "";
		record.sequence = recordDoc["sequence"] | 0ULL;
		const uint64_t maxEntries = recordDoc["maxEntries"] | 0ULL;
		if (strcmp(payloadOp, FreshJournalOpToString(record.op)) != 0 || record.sequence == 0 ||
		    record.sequence == UINT64_MAX || maxEntries > SIZE_MAX ||
		    (record.op != FreshJournalOp::Append && maxEntries != 0)) {
			state->degraded = true;
			journalRecovered = true;
			break;
		}
		record.maxEntries = static_cast<size_t>(maxEntries);
		if (advanceSequence) _nextPendingSequence = std::max(_nextPendingSequence, record.sequence + 1);
		if (record.sequence <= state->checkpointSequence) {
			journalCleanupNeeded = true;
			cooperativeReplayYield(true);
			continue;
		}
		if (record.sequence <= state->lastSequence) {
			state->degraded = true;
			journalRecovered = true;
			break;
		}
		record.id = recordDoc["id"] | "";
		if (record.op != FreshJournalOp::Delete) {
			JsonDocument document;
			FreshResult cloneResult = FreshCloneJson(
			    document,
			    recordDoc["doc"].as<JsonVariantConst>(),
			    "journal document"
			);
			if (cloneResult) {
				cloneResult = record.doc.assign(std::move(document), _config.memory.allocation);
			}
			if (!cloneResult) {
				state->degraded = true;
				file.close();
				return cloneResult;
			}
		}
		FreshResult applyResult = applyRecord(state, record);
		if (!applyResult) {
			state->degraded = true;
			file.close();
			return applyResult;
		}
		state->recordsSinceSnapshot++;
		if (payloadSize > std::numeric_limits<size_t>::max() - state->bytesSinceSnapshot) {
			file.close();
			return FreshResult::failure(FreshStatus::CorruptData, "journal byte counter overflow");
		}
		state->bytesSinceSnapshot += payloadSize;
		cooperativeReplayYield(true);
	}
	file.close();
	if (journalRecovered || journalCleanupNeeded) {
		state->snapshotRequired = true;
	}
	return FreshLoadResult(
	    journalRecovered ? FreshLoadStatus::LoadedWithRecoveredJournal : FreshLoadStatus::LoadedOk,
	    journalRecovered ? "journal recovered with corruption" : "journal loaded"
	);
}

FreshResult Fresh::loadModel(
    const std::shared_ptr<FreshModel::State> &state, FreshModelLoadInfo &info
) {
	FreshResult snapshotResult = loadSnapshot(state);
	const bool snapshotFailed = !snapshotResult;
	FreshResult journalResult = loadJournal(state);
	const bool journalFailed = !journalResult;
	info.snapshotStatus = snapshotResult.status;
	info.snapshotMessage = snapshotResult.message;
	info.journalStatus = journalResult.status;
	info.journalMessage = journalResult.message;
	const std::string &journalMessage = journalResult.message;

	FreshLoadStatus status = FreshLoadStatus::LoadedOk;
	const char *message = "model loaded";
	if (snapshotResult.status == FreshStatus::OutOfMemory) {
		status = FreshLoadStatus::FailedToLoad;
		message = "out of memory loading snapshot";
	} else if (snapshotFailed && journalFailed) {
		status = FreshLoadStatus::FailedToLoad;
		message = "failed to load snapshot and journal";
	} else if (snapshotFailed && journalMessage == "journal not found") {
		status = FreshLoadStatus::FailedToLoad;
		message = "failed to load snapshot and journal";
	} else if (snapshotFailed) {
		status = FreshLoadStatus::LoadedWithCorruptSnapshot;
		message = "model loaded with corrupt snapshot";
	} else if (journalFailed) {
		status = FreshLoadStatus::FailedToLoad;
		message = "failed to load journal";
	} else {
		FreshLoadStatus snapshotStatus = FreshLoadStatusFromResult(snapshotResult);
		FreshLoadStatus journalStatus = FreshLoadStatusFromResult(journalResult);
		if (snapshotStatus == FreshLoadStatus::LoadedWithCorruptSnapshot) {
			status = snapshotStatus;
			message = "model loaded with recovered snapshot slot";
		} else if (journalStatus == FreshLoadStatus::LoadedWithRecoveredJournal) {
			status = journalStatus;
			message = "model loaded with recovered journal";
		}
	}

	state->hasDurableBaseline = status != FreshLoadStatus::FailedToLoad;
	state->snapshotRequired = state->snapshotRequired || status == FreshLoadStatus::LoadedWithCorruptSnapshot;
	state->durableSequence = state->lastSequence;
	state->dirty = state->snapshotRequired;
	state->pending.clear();
	state->degraded = status != FreshLoadStatus::LoadedOk;
	if (status == FreshLoadStatus::FailedToLoad) {
		return FreshResult::failure(FreshStatus::CorruptData, message, static_cast<size_t>(status));
	}
	return FreshLoadResult(status, message);
}

FreshResult Fresh::recordToJson(const FreshPendingRecord &record, JsonDocument &out) {
	JsonDocument doc(&FreshJsonAllocator());
	FreshResult result = FreshJsonSet(doc["sequence"], record.sequence, doc, "journal sequence");
	if (!result) return result;
	result = FreshJsonSet(doc["op"], FreshJournalOpToString(record.op), doc, "journal operation");
	if (!result) return result;
	result = FreshJsonSet(doc["id"], record.id, doc, "journal id");
	if (!result) return result;
	if (record.op == FreshJournalOp::Delete) {
		result = FreshJsonSet(doc["doc"], nullptr, doc, "journal document");
	} else {
		result = FreshJsonSet(
		    doc["doc"],
		    record.doc.as<JsonVariantConst>(),
		    doc,
		    "journal document"
		);
	}
	if (!result) return result;
	if (record.op == FreshJournalOp::Append && record.maxEntries > 0) {
		result = FreshJsonSet(doc["maxEntries"], record.maxEntries, doc, "journal retention");
		if (!result) return result;
	}
	result = FreshValidateJsonDocument(doc, "journal record");
	if (!result) return result;
	out = std::move(doc);
	return FreshResult::success("journal record constructed");
}

FreshResult Fresh::syncDirty(bool force, BackgroundSync *background) {
	if (background != nullptr) {
		background->moreWork = false;
		background->modelFailure = false;
	}
	// Preserve the pre-existing shutdown/format barrier through callback dispatch.
	// Application callbacks must not invoke blocking persistence operations.
	FreshLock completionBarrier(*_syncMutex);
	if (!completionBarrier) {
		return FreshResult::failure(FreshStatus::InternalError, "failed to lock sync completion barrier");
	}
	FreshSyncReport report;
	bool hadWork = false;
	FreshResult result = syncDirtyImpl(force, report, hadWork, background);
	if (hadWork || !result) {
		report.status = result.status;
		// Do not introduce an extra string allocation while reporting OutOfMemory.
		if (result.status != FreshStatus::OutOfMemory) report.message = result.message;
		if (!result && report.stage == FreshSyncStage::None) {
			report.stage = FreshSyncStage::Preflight;
		}
		emitSync(result, std::move(report));
	}
	return result;
}

FreshResult Fresh::syncDirtyImpl(
    bool force, FreshSyncReport &report, bool &hadWork, BackgroundSync *background
) {
	if (!_storage || !_storage->isMounted()) {
		return FreshResult::failure(FreshStatus::StorageUnavailable, "storage is unavailable");
	}
	FreshStorageScope storageScope(_storage.get());
	const bool paged = background != nullptr && !force;

	// Legacy RAM-only imports can introduce states with no storage ID.
	std::vector<std::shared_ptr<FreshModel::State>> missingIds;
	std::set<std::string> reservedIds;
	{
		FreshLock lock(*_mutex);
		if (!lock || !_initialized) {
			return FreshResult::failure(FreshStatus::NotInitialized, "database not initialized");
		}
		for (const auto &entry : _models) {
			if (!entry.second->storageId.empty()) reservedIds.insert(entry.second->storageId);
			else if (!entry.second->dropped) missingIds.push_back(entry.second);
		}
	}
	for (const auto &state : missingIds) {
		std::string id;
		FreshResult allocation = allocateUniqueStorageId(reservedIds, id);
		if (!allocation) return allocation;
		FreshLock lock(*_mutex);
		if (state->dropped || !state->storageId.empty()) continue;
		if (std::any_of(_models.begin(), _models.end(), [&](const auto &entry) {
			    return entry.second->storageId == id;
		    })) {
			return FreshResult::failure(FreshStatus::Busy, "model storage ID reserved during sync");
		}
		reservedIds.insert(id);
		state->storageId = std::move(id);
		state->storageEpoch++;
		state->snapshotRequired = true;
		_manifestDirty = true;
		_manifestEpoch++;
	}
	std::vector<FreshModelSyncBatch> models;
	uint32_t manifestEpoch = 0;
	uint64_t cutoff = 0;
	{
		FreshLock lock(*_mutex);
		if (!lock || !_initialized) {
			return FreshResult::failure(FreshStatus::NotInitialized, "database not initialized");
		}
		cutoff = _nextPendingSequence - 1;
		manifestEpoch = _manifestEpoch;
		models.reserve(_models.size());
		for (const auto &entry : _models) {
			const auto &state = entry.second;
			FreshModelSyncBatch model;
			model.state = state;
			model.name = entry.first;
			model.storageId = state->storageId;
			model.type = state->type;
			model.dropped = state->dropped;
			model.storageEpoch = state->storageEpoch;
			model.maxSnapshotBytes = _config.maxSnapshotBytes;
			models.push_back(std::move(model));
		}
	}

	const auto startWork = [&] {
		if (hadWork) return;
		hadWork = true;
		emitEvent({.type = FreshEventType::SyncStarted, .result = FreshResult::success("sync started")});
	};
	const auto describe = [&](FreshSyncStage stage, FreshSyncPayload payload,
	                          const std::string &name, size_t limit = 0) {
		report.stage = stage;
		report.payload = payload;
		report.modelName = name;
		report.expectedBytes = 0;
		report.actualBytes = 0;
		report.limitBytes = limit;
		report.attemptedWrite = false;
	};
	const auto stale = [](const FreshModelSyncBatch &model, const FreshModel::State &state) {
		return state.dropped || state.storageEpoch != model.storageEpoch;
	};
	const auto needsCheckpoint = [&](const FreshModel::State &state) {
		return (force && state.durableSequence > state.checkpointSequence) ||
		    (paged && state.durableSequence > state.checkpointSequence &&
		     (FreshShouldCheckpointRecords(state.recordsSinceSnapshot, 0, _config.snapshotRecordThreshold) ||
		      FreshShouldCheckpointBytes(state.bytesSinceSnapshot, 0, _config.snapshotBytesThreshold)));
	};
	const auto ready = [&](const FreshModel::State &state) {
		if (!state.hasDurableBaseline || state.snapshotRequired) {
			return !paged || state.checkpointRetry.ready(millis());
		}
		return (!state.pending.empty() && (!paged || state.journalRetry.ready(millis()))) ||
		    (needsCheckpoint(state) && (!paged || state.checkpointRetry.ready(millis())));
	};

	const auto syncModel = [&](FreshModelSyncBatch &model,
	                           const std::shared_ptr<FreshModel::State> &state) -> FreshResult {
		startWork();
		model.path = modelPath(model.storageId);
		model.journalPath = modelFile(model.storageId, FreshJournalFile);
		bool repair = false;
		{
			FreshLock lock(*_mutex);
			repair = !state->hasDurableBaseline || state->snapshotRequired;
		}

		// The pending deque remains authoritative until the corresponding prefix
		// has been synchronized. Capture only one page of shared records at a time.
		while (!repair) {
			std::vector<FreshPendingRecord> pending;
			pending.reserve(FreshBackgroundJournalRecords);
			size_t pendingBytes = 0;
			{
				FreshLock lock(*_mutex);
				if (stale(model, *state)) return FreshResult::success();
				if (paged && !state->journalRetry.ready(millis())) break;
				for (const FreshPendingRecord &entry : state->pending) {
					if (entry.sequence > cutoff || pending.size() == FreshBackgroundJournalRecords) break;
					const size_t bytes = entry.preparedJournalBytes - 1 +
					    FreshMessagePackSequenceBytes(entry.sequence);
					if (!pending.empty() && (pendingBytes >= FreshBackgroundJournalBytes ||
					    bytes > FreshBackgroundJournalBytes - pendingBytes)) break;
					pendingBytes += bytes;
					pending.push_back(entry);
				}
			}
			if (pending.empty()) break;

			FreshModelSyncResult written;
			written.result = [&]() -> FreshResult {
				model.records.clear();
				model.records.reserve(pending.size());
				for (const FreshPendingRecord &entry : pending) {
					describe(FreshSyncStage::Preflight, FreshSyncPayload::Journal, model.name,
					         _config.maxJournalRecordBytes);
					JsonDocument json(&FreshJsonAllocator());
					FreshResult result = recordToJson(entry, json);
					if (!result) return result;
					const size_t bytes = measureMsgPack(json);
					report.expectedBytes = report.actualBytes = bytes;
					result = checkPayloadSize(bytes, _config.maxJournalRecordBytes, "journal record");
					if (!result) return result;
					FreshJournalSyncRecord record;
					record.sequence = entry.sequence;
					record.op = entry.op;
					result = FreshAllocateBuffer(record.payload, bytes, "journal record",
					                             FreshAllocationCategory::JournalPayload);
					if (!result) return result;
					if (serializeMsgPack(json, record.payload.data(), bytes) != bytes) {
						return FreshResult::failure(FreshStatus::InternalError, "failed to serialize journal record");
					}
					model.records.push_back(std::move(record));
				}
				FreshResult space = checkFreeSpace(pendingBytes + pending.size() * FreshJournalHeaderSize);
				if (!space) return space;
				written = FreshWriteJournalPage(model, report, _config.maxJournalRecordBytes);
				return written.result;
			}();
			{
				FreshLock lock(*_mutex);
				if (stale(model, *state)) return FreshResult::success();
				for (size_t index = 0; index < written.recordsWritten; ++index) {
					if (state->pending.empty() || state->pending.front().sequence != pending[index].sequence) {
						return FreshResult::failure(FreshStatus::InternalError, "journal prefix changed during sync");
					}
					state->durableSequence = state->pending.front().sequence;
					state->pending.pop_front();
				}
				state->recordsSinceSnapshot += static_cast<uint32_t>(std::min<size_t>(
				    written.recordsWritten, UINT32_MAX - state->recordsSinceSnapshot));
				state->bytesSinceSnapshot += std::min(
				    written.bytesWritten, SIZE_MAX - state->bytesSinceSnapshot);
				if (written.result) {
					state->journalRetry = {};
				} else {
					state->journalRetry.fail(_config.syncIntervalMS);
					if (report.stage == FreshSyncStage::JournalWrite && report.attemptedWrite) {
						// A write or sync failure may have left an unreadable tail.
						state->snapshotRequired = true;
						state->checkpointRetry = state->journalRetry;
					}
				}
				state->dirty = state->snapshotRequired || !state->pending.empty();
			}
			model.records.clear();
			if (background != nullptr && report.attemptedWrite) vTaskDelay(1);
			if (!written.result) return written.result;
			if (paged) break;
		}

		std::vector<FreshDocument> documents;
		{
			FreshLock lock(*_mutex);
			if (stale(model, *state)) return FreshResult::success();
			if (paged && !state->checkpointRetry.ready(millis())) return FreshResult::success();
			if (!repair && !needsCheckpoint(*state)) return FreshResult::success();
			model.checkpointSequence = repair ? state->lastSequence : state->durableSequence;
			if (repair) FreshCaptureSnapshotDocuments(*state, documents);
		}
		describe(FreshSyncStage::Preflight, FreshSyncPayload::Snapshot, model.name, model.maxSnapshotBytes);
		bool snapshotWritten = false;
		bool needsRepair = false;
		FreshResult checkpoint = [&]() -> FreshResult {
			if (!repair) {
				// Replay into private state without updating the live sequence allocator.
				auto replay = std::make_shared<FreshModel::State>(_config.memory.allocation);
				replay->storageId = model.storageId;
				replay->type = model.type;
				FreshResult result = loadSnapshot(replay, false);
				if (!result) {
					needsRepair = result.status == FreshStatus::CorruptData;
					return result;
				}
				result = loadJournal(replay, false);
				if (!result) {
					needsRepair = result.status == FreshStatus::CorruptData;
					return result;
				}
				if (FreshLoadStatusFromResult(result) == FreshLoadStatus::LoadedWithRecoveredJournal ||
				    replay->lastSequence != model.checkpointSequence) {
					needsRepair = true;
					return FreshResult::failure(FreshStatus::CorruptData, "checkpoint replay did not reach a clean durable sequence");
				}
				FreshCaptureSnapshotDocuments(*replay, documents);
			}
			FreshResult result = FreshBuildSnapshot(model, documents, report, background != nullptr);
			if (!result) return result;
			result = checkFreeSpace(FreshSlotHeaderSize + model.snapshotPayloadBytes);
			if (!result) return result;
			report.stage = FreshSyncStage::SnapshotWrite;
			return FreshWriteSnapshotBatch(model, snapshotWritten, report);
		}();
		model.snapshot.clear();
		{
			FreshLock lock(*_mutex);
			if (stale(model, *state)) return FreshResult::success();
			if (snapshotWritten) {
				state->hasDurableBaseline = true;
				state->checkpointSequence = model.checkpointSequence;
				state->durableSequence = model.checkpointSequence;
				state->recordsSinceSnapshot = 0;
				state->bytesSinceSnapshot = 0;
			}
			if (checkpoint) {
				state->snapshotRequired = false;
				state->checkpointRetry = {};
				if (repair) state->journalRetry = {};
			} else {
				state->snapshotRequired = state->snapshotRequired || needsRepair || snapshotWritten;
				state->checkpointRetry.fail(_config.syncIntervalMS);
			}
			state->dirty = state->snapshotRequired || !state->pending.empty();
		}
		// Retire a repaired journal in short batches. Destroy the records after
		// releasing the lock, since they may own the last reference to old JSON.
		if (repair && snapshotWritten) {
			std::vector<FreshPendingRecord> retired;
			retired.reserve(FreshBackgroundJournalRecords);
			for (;;) {
				{
					FreshLock lock(*_mutex);
					if (stale(model, *state)) break;
					while (retired.size() < FreshBackgroundJournalRecords && !state->pending.empty() &&
					       state->pending.front().sequence <= model.checkpointSequence) {
						retired.push_back(std::move(state->pending.front()));
						state->pending.pop_front();
					}
					state->dirty = state->snapshotRequired || !state->pending.empty();
				}
				if (retired.empty()) break;
				retired.clear();
			}
		}
		return checkpoint;
	};

	FreshResult firstFailure = FreshResult::success();
	FreshSyncReport firstReport;
	const auto rememberFailure = [&](const FreshResult &result) {
		if (firstFailure && !result) {
			firstFailure = result;
			firstReport = report;
		}
	};
	auto current = paged ? std::upper_bound(
	    models.begin(), models.end(), background->afterModel,
	    [](const std::string &name, const FreshModelSyncBatch &model) { return name < model.name; }
	) : models.begin();
	for (size_t visited = 0; visited < models.size(); ++visited) {
		if (current == models.end()) current = models.begin();
		FreshModelSyncBatch &model = *current++;
		const auto state = std::static_pointer_cast<FreshModel::State>(model.state);
		{
			FreshLock lock(*_mutex);
			if (stale(model, *state) || !ready(*state)) continue;
		}
		rememberFailure(syncModel(model, state));
		if (paged) {
			background->afterModel = model.name;
			break;
		}
	}

	bool publishManifest = false;
	{
		FreshLock lock(*_mutex);
		publishManifest = _manifestDirty && _manifestEpoch == manifestEpoch &&
		    std::all_of(models.begin(), models.end(), [](const FreshModelSyncBatch &model) {
			    return model.dropped ||
			        std::static_pointer_cast<FreshModel::State>(model.state)->hasDurableBaseline;
		    });
	}
	if (publishManifest) {
		startWork();
		describe(FreshSyncStage::Preflight, FreshSyncPayload::Manifest, {}, FreshMaxPersistedPayloadBytes);
		JsonDocument manifest(&FreshJsonAllocator());
		FreshResult result = FreshBuildSyncManifest(models, manifest);
		if (!result) return result;
		const size_t bytes = measureMsgPack(manifest);
		report.expectedBytes = report.actualBytes = bytes;
		result = checkPayloadSize(bytes, FreshMaxPersistedPayloadBytes, "manifest");
		if (!result) return result;
		result = checkFreeSpace(FreshSlotHeaderSize + bytes);
		if (!result) return result;
		report.stage = FreshSyncStage::ManifestWrite;
		result = writeManifest(manifest, bytes, &report);
		if (!result) return result;
		FreshLock lock(*_mutex);
		if (_manifestEpoch == manifestEpoch) _manifestDirty = false;
	}
	for (const FreshModelSyncBatch &model : models) {
		if (!model.dropped) continue;
		const auto state = std::static_pointer_cast<FreshModel::State>(model.state);
		{
			FreshLock lock(*_mutex);
			if (_manifestDirty || _manifestEpoch != manifestEpoch ||
			    (paged && !state->journalRetry.ready(millis()))) continue;
		}
		startWork();
		describe(FreshSyncStage::Cleanup, FreshSyncPayload::None, model.name);
		FreshModelSyncBatch cleanup;
		cleanup.path = modelPath(model.storageId);
		cleanup.journalPath = modelFile(model.storageId, FreshJournalFile);
		const FreshResult result = model.storageId.empty()
		    ? FreshResult::success() : FreshDeleteModelBatch(cleanup, report).result;
		{
			FreshLock lock(*_mutex);
			if (result) {
				auto found = _models.find(model.name);
				if (found != _models.end() && found->second == state) _models.erase(found);
			} else {
				state->journalRetry.fail(_config.syncIntervalMS);
			}
		}
		rememberFailure(result);
	}

	if (paged) {
		FreshLock lock(*_mutex);
		background->moreWork = std::any_of(_models.begin(), _models.end(), [&](const auto &entry) {
			return !entry.second->dropped && ready(*entry.second);
		});
	}
	if (!firstFailure) {
		report = std::move(firstReport);
		if (background != nullptr) background->modelFailure = true;
		return firstFailure;
	}
	const FreshResult result = FreshResult::success(hadWork ? "database synced" : "nothing dirty");
	if (hadWork) emitEvent({.type = FreshEventType::SyncFinished, .result = result});
	return result;
}

FreshResult Fresh::flush() {
	{
		FreshLock lock(*_mutex);
		if (!_initialized) {
			return FreshResult::failure(FreshStatus::NotInitialized, "database not initialized");
		}
		if (_stopping) {
			return FreshResult::failure(FreshStatus::Busy, "database is stopping");
		}
	}
	return syncDirty(false);
}

FreshResult Fresh::forceSyncAsync() {
	TaskHandle_t handle = nullptr;
	{
		FreshLock lock(*_mutex);
		if (!_initialized) {
			return FreshResult::failure(FreshStatus::NotInitialized, "database not initialized");
		}
		if (_stopping) {
			return FreshResult::failure(FreshStatus::Busy, "database is stopping");
		}
		_forceSyncRequested = true;
		handle = _syncTaskHandle;
	}
	if (handle != nullptr) {
		xTaskNotifyGive(handle);
	}
	return FreshResult::success("sync requested");
}

FreshResult Fresh::forceSync() {
	{
		FreshLock lock(*_mutex);
		if (!_initialized) {
			return FreshResult::failure(FreshStatus::NotInitialized, "database not initialized");
		}
		if (_stopping) {
			return FreshResult::failure(FreshStatus::Busy, "database is stopping");
		}
	}
	return syncDirty(true);
}
