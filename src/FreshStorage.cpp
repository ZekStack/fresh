#include "Fresh.h"
#include "internal/FreshInternal.h"
#include "internal/FreshMemory.h"
#include "internal/FreshSegments.h"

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
	FreshSegments::Plan segmentPlan;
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
	if (file.error() || (!headerOk && file.size() >= FreshSlotHeaderSize)) {
		const int err = file.error();
		file.close();
		std::string message = "failed to read durable slot header";
		if (err != 0) message += " (errno=" + std::to_string(err) + ")";
		return FreshResult::failure(FreshStatus::FileSystemError, message.c_str());
	}
	if (!headerOk || magic != FreshSlotMagic || version != FreshSlotVersion || !slotGeneration || payloadSize == 0 ||
	    payloadSize > FreshMaxPersistedPayloadBytes || payloadSize > maxPayloadBytes ||
	    file.available() != static_cast<int>(payloadSize)) {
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
	const int readErr = file.error();
	file.close();
	if (read != static_cast<int>(bytes.size()) || readErr != 0) {
		std::string message = "short durable slot read";
		if (readErr != 0) message += " (errno=" + std::to_string(readErr) + ")";
		return FreshResult::failure(FreshStatus::FileSystemError, message.c_str());
	}
	if (FreshSlotCRC(slotGeneration, bytes.data(), bytes.size()) != expectedChecksum) {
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
		if (!readResult && readResult.status == FreshStatus::FileSystemError) {
			candidate.clear();
			candidateGeneration = 0;
			readResult = FreshReadSlotFile(path, candidate, candidateGeneration, maxPayloadBytes);
		}
		if (!readResult) {
			if (readResult.status != FreshStatus::CorruptData &&
			    readResult.status != FreshStatus::FileSystemError) {
				result.missing = false;
				result.result = readResult;
				return result;
			}
			// Preserve an I/O failure if neither slot can be loaded.
			if (lastFailure.status != FreshStatus::FileSystemError ||
			    readResult.status == FreshStatus::FileSystemError) {
				lastFailure = readResult;
			}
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
	FreshWriteU32(file, FreshSlotCRC(nextGeneration, bytes.data(), bytes.size()));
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
	if (!payload["segments"].is<JsonArrayConst>()) {
		return FreshResult::failure(FreshStatus::CorruptData, "snapshot index missing");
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
    FreshSyncReport &report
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

	result = FreshSegments::plan(documents, batch.maxSnapshotBytes, batch.segmentPlan);
	report.expectedBytes = report.actualBytes = result ? batch.segmentPlan.dataBytes : result.affectedCount;
	if (!result) return result;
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

#include "internal/FreshJournal.h"

FreshResult FreshWriteJournalRecord(
    File &file, const FreshJournalSyncRecord &record, uint8_t index, uint32_t &pageCRC
) {
	uint8_t header[FreshJournalHeaderSize];
	pageCRC = FreshJournal::recordHeader(
	    header, index, record.op, static_cast<uint32_t>(record.payload.size()),
	    FreshCRC32(record.payload.data(), record.payload.size()), pageCRC
	);
	if (file.write(header, sizeof(header)) != sizeof(header) ||
	    file.write(record.payload.data(), record.payload.size()) != record.payload.size() ||
	    file.getWriteError() != 0) {
		return FreshResult::failure(FreshStatus::FileSystemError, "failed to write journal");
	}
	return FreshResult::success("journal record written");
}

FreshResult FreshWriteSnapshotBatch(
    FreshModelSyncBatch &batch, const std::vector<FreshDocument> &documents,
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

	FreshSlotReadResult slot = readDurableSlot(batch.path, FreshSnapshotFile);
	if (!slot.result) return slot.result;
	if (slot.generation >= UINT64_MAX - 1) {
		return FreshResult::failure(FreshStatus::InternalError, "snapshot generation exhausted");
	}
	report.attemptedWrite = true;
	auto result = FreshSegments::stage(batch.path, slot.generation + 1, slot.payload,
	                                   documents, batch.segmentPlan, batch.snapshot);
	if (!result) return result;
	const size_t descriptorBytes = measureMsgPack(batch.snapshot);
	// The first verified descriptor publishes the checkpoint. Mirror only
	// metadata before reclaiming anything used by the prior checkpoint.
	for (unsigned copy = 0; copy < 2; ++copy) {
		JsonDocument verified(&FreshJsonAllocator());
		result = writeDurableSlot(batch.path, FreshSnapshotFile, batch.snapshot, slot.generation + copy,
		                          FreshMaxPersistedPayloadBytes, descriptorBytes, &report, &verified);
		if (!result) return result;
		result = FreshValidateSnapshotPayload(verified, batch.storageId, batch.type,
		                                      batch.checkpointSequence, batch.snapshotRecordCount);
		if (!result) return result;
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
	return FreshSegments::collect(batch.path, batch.snapshot);
}

FreshModelSyncResult FreshWriteJournalPage(
    const FreshModelSyncBatch &batch,
    FreshSyncReport &report,
    size_t maxJournalRecordBytes, size_t maxJournalBytes, bool &compact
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

	File file;
	result.result = FreshFS.storage()->open(batch.journalPath.c_str(), FreshOpenMode::Append, file);
	if (!result.result) return result;

	size_t required = FreshJournal::PageSize + FreshJournal::CommitSize;
	for (const auto &record : batch.records) required += FreshJournalHeaderSize + record.payload.size();
	if (required > maxJournalBytes || file.size() > maxJournalBytes - required) {
		// Do not append past the recovery budget, even if a checkpoint
		// repeatedly fails. Capture the live model at a fresh cutoff instead.
		compact = true;
		result.result = file.close();
		return result;
	}
	uint8_t header[FreshJournal::PageSize];
	uint32_t pageCRC = FreshJournal::pageHeader(
	    header, batch.storageId, file.size(), static_cast<uint8_t>(batch.records.size())
	);
	report.attemptedWrite = true;
	if (file.error() || file.write(header, sizeof(header)) != sizeof(header)) {
		result.result = FreshResult::failure(FreshStatus::FileSystemError, "failed to write journal page header");
		return result;
	}

	size_t payloadBytes = 0;
	uint8_t index = 0;
#if defined(FRESH_TESTING)
	const size_t interruptedRecord = partialJournalWriteRecord.exchange(0);
#endif
	for (const FreshJournalSyncRecord &record : batch.records) {
		report.expectedBytes = report.actualBytes = record.payload.size();
#if defined(FRESH_TESTING)
		if (index + 1U == interruptedRecord) {
			file.write('F');
			file.write('R');
			result.result = FreshResult::failure(FreshStatus::FileSystemError, "injected partial journal write");
			return result;
		}
#endif
		result.result = FreshWriteJournalRecord(file, record, index++, pageCRC);
		if (!result.result) return result;
		payloadBytes += record.payload.size();
	}

	report.expectedBytes = report.actualBytes = payloadBytes;
	report.limitBytes = 0;
	// Never publish a commit marker until the whole page has reached storage.
	result.result = file.sync();
#if defined(FRESH_TESTING)
	journalSyncCount.fetch_add(1);
	if (injectJournalSyncFailure.exchange(false)) {
		result.result = FreshResult::failure(FreshStatus::FileSystemError, "injected journal sync failure");
	}
#endif
	if (!result.result) return result;
	uint8_t marker[FreshJournal::CommitSize];
	FreshJournal::commitMarker(marker, pageCRC);
	if (file.write(marker, sizeof(marker)) != sizeof(marker) || file.getWriteError() != 0) {
		result.result = FreshResult::failure(FreshStatus::FileSystemError, "failed to commit journal page");
		return result;
	}
	result.result = file.syncAndClose();
	// The last sync can fail after a complete marker reached disk. Retire
	// nothing and require snapshot repair before any further append.
	if (result.result) {
		result.recordsWritten = batch.records.size();
		result.bytesWritten = payloadBytes;
	}
	return result;
}

FreshModelSyncResult FreshDeleteModelBatch(const FreshModelSyncBatch &batch, FreshSyncReport &report) {
	FreshModelSyncResult result;
	report.attemptedWrite = true;
	FreshStorage *storage = FreshCurrentStorage();
	if (storage == nullptr) {
		result.result = FreshResult::failure(FreshStatus::StorageUnavailable, "storage is unavailable");
		return result;
	}
	FreshResult removed = FreshRemoveDirectoryTree(*storage, batch.path);
	if (!removed) {
		result.result = removed;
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

FreshResult FreshSegments::restore(
    const std::string &path, const std::string &id, FreshModelType type,
    const std::vector<FreshDocument> &documents, size_t limit
) {
	bool exists = false;
	auto result = FreshFS.exists(path.c_str(), exists);
	if (!result) return result;
	if (exists) return FreshResult::failure(FreshStatus::FileSystemError, "restore target exists");
	FreshModelSyncBatch batch;
	batch.storageId = id;
	batch.type = type;
	batch.path = path;
	batch.journalPath = FreshJoinPath(path, FreshJournalFile);
	batch.maxSnapshotBytes = limit;
	FreshSyncReport report;
	result = FreshBuildSnapshot(batch, documents, report);
	if (!result) return result;
	bool written = false;
	return FreshWriteSnapshotBatch(batch, documents, written, report);
}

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
		std::vector<FreshDirectoryEntry> entries;
		FreshResult listing = FreshCurrentStorage()->listDirectory(FreshJoinPath(_rootPath, "models").c_str(), entries);
		if (!listing) return listing;
		if (!entries.empty()) {
			return FreshResult::failure(FreshStatus::CorruptData, "manifest missing with existing model data");
		}
		// Publish the empty registry before the first model can leave an
		// orphan. A reset during provisioning can only leave a staging file.
		JsonDocument empty(&FreshJsonAllocator());
		auto created = FreshBuildSyncManifest({}, empty);
		if (!created) return created;
		const size_t bytes = measureMsgPack(empty);
		created = writeDurableSlot(_rootPath, "provision", empty, 0, FreshMaxPersistedPayloadBytes, bytes);
		if (!created) return created;
		created = FreshCurrentStorage()->rename(
		    FreshSlotPath(_rootPath, "provision", 'b').c_str(),
		    FreshSlotPath(_rootPath, FreshManifestFile, 'b').c_str());
		if (!created) return created;
		return writeDurableSlot(_rootPath, FreshManifestFile, empty, 1, FreshMaxPersistedPayloadBytes, bytes);
	}
	FreshResult manifestValid = FreshValidateManifestPayload(manifestSlot.payload);
	if (!manifestValid) {
		return manifestValid;
	}

	JsonArrayConst modelsArray = manifestSlot.payload["models"].as<JsonArrayConst>();
	std::set<std::string> storageIds;
	size_t failedCount = 0;
	size_t firstFailedIndex = 0;
	const bool recoverJournalIO =
	    _config.recoveryPolicy == FreshRecoveryPolicy::QuarantineFailedModelsAndUnreadableJournals;
	for (JsonObjectConst modelObject : modelsArray) {
		const char *name = modelObject["name"] | "";
		const char *storageId = modelObject["storageId"] | "";
		const char *type = modelObject["type"] | "";
		if (!FreshIsValidName(name) || !FreshIsValidName(storageId) ||
		    (strcmp(type, "general") != 0 && strcmp(type, "stream") != 0)) {
			return FreshResult::failure(FreshStatus::CorruptData, "manifest contains invalid model metadata");
		}
		if (_models.find(name) != _models.end() || !storageIds.insert(storageId).second) {
			return FreshResult::failure(FreshStatus::CorruptData, "manifest contains duplicate model metadata");
		}
		FreshModelLoadInfo info;
		std::shared_ptr<FreshModel::State> state;
		const uint64_t nextSequence = _nextPendingSequence;
		const auto load = [&] {
			state = std::make_shared<FreshModel::State>(_config.memory.allocation);
			state->name = name;
			state->storageId = storageId;
			state->type = FreshModelTypeFromString(type);
			info.modelName = name;
			info.modelType = state->type;
			info.storageId = storageId;
			return loadModel(state, info);
		};
		const auto unreadableJournal = [&] {
			return info.snapshotStatus == FreshStatus::Ok && info.journalStatus == FreshStatus::FileSystemError;
		};
		FreshResult loadResult = load();
		if (recoverJournalIO && unreadableJournal()) {
			// A failed replay can have applied earlier committed pages. Retry on
			// a fresh state so stream entries and counters are restored only once.
			state.reset();
			_nextPendingSequence = nextSequence;
			loadResult = load();
		}
		FreshLoadStatus loadStatus = loadResult ? FreshLoadStatusFromResult(loadResult)
		                                        : FreshLoadStatus::FailedToLoad;
		if (!loadResult && _config.recoveryPolicy != FreshRecoveryPolicy::Strict &&
		    (loadResult.status == FreshStatus::CorruptData || (recoverJournalIO && unreadableJournal()))) {
			// Reserve the registry entry and immutable storage ID. An incomplete
			// prefix must never become a writable baseline or a backup source.
			state->quarantined = true;
			state->dirty = state->snapshotRequired = false;
			state->docs.clear();
			state->streamEntries.clear();
			loadStatus = FreshLoadStatus::Quarantined;
		}
		_models.emplace(state->name, state);
		info.status = loadStatus;
		info.degraded = loadStatus != FreshLoadStatus::LoadedOk;
		info.message = loadResult.message;
		if (info.degraded) {
			_diagnostics.degradedModelCount++;
		}
		if (loadStatus == FreshLoadStatus::FailedToLoad) {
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
		return FreshResult::failure(first.snapshotStatus != FreshStatus::Ok
		    ? first.snapshotStatus : first.journalStatus, message.c_str());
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
	// Do not retire model directories while a valid fallback still references
	// the previous registry. Replicate just the small verified descriptor.
	return writeDurableSlot(_rootPath, FreshManifestFile, manifest, slot.generation + 1,
	                        FreshMaxPersistedPayloadBytes, payloadBytes, report);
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
	    FreshMaxPersistedPayloadBytes
	);
	if (!snapshotSlot.result) {
		state->degraded = true;
		return snapshotSlot.result;
	}
	if (snapshotSlot.missing) {
		return FreshResult::failure(FreshStatus::CorruptData, "snapshot not found");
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
	auto loaded = FreshSegments::read(modelPath(state->storageId), snapshotSlot.payload,
	    _config.maxSnapshotBytes, _config.memory.allocation, [&](JsonDocument &&doc) {
		std::string id;
		if (state->type == FreshModelType::General) {
			id = doc["_id"] | "";
			if (id.empty() || loadedDocs.count(id)) {
				return FreshResult::failure(FreshStatus::CorruptData, "snapshot contains invalid document id");
			}
		}
		FreshDocument record;
		auto assigned = record.assign(std::move(doc), _config.memory.allocation);
		if (!assigned) return assigned;
		if (state->type == FreshModelType::Stream) loadedStreamEntries.push_back(std::move(record));
		else loadedDocs.emplace(std::move(id), std::move(record));
		return FreshResult::success();
	});
	if (!loaded) return loaded;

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

	File file;
	FreshResult opened = FreshFS.storage()->open(path.c_str(), FreshOpenMode::Read, file);
	if (!opened) return opened;
	const size_t length = file.size();
	FreshJournal::Reader input{file, length};
	const auto readFailure = [&](const char *part) {
		const std::string message = std::string("journal ") + part + " read failed at " +
		    std::to_string(length - input.remaining - input.taken) + "/" + std::to_string(length) +
		    " (requested=" + std::to_string(input.taken) + ", read=" + std::to_string(input.received) +
		    ", errno=" + std::to_string(file.error()) + ")";
		return FreshResult::failure(FreshStatus::FileSystemError, message.c_str());
	};
	if (file.error()) return readFailure("initial");
	uint64_t previous = 0;
	bool incomplete = false;
	bool cleanup = false;
	size_t recordsSinceYield = 0;
	uint32_t lastYield = millis();
	while (input.remaining > 0) {
		const size_t offset = length - input.remaining;
		uint8_t header[FreshJournal::PageSize] = {};
		if (!input.read(header, sizeof(header))) return readFailure("page header");
		const uint8_t count = header[7];
		uint8_t expected[FreshJournal::PageSize];
		uint32_t pageCRC = FreshJournal::pageHeader(expected, state->storageId, offset, count);
		if ((input.taken >= 8 && (count == 0 || count > FreshBackgroundJournalRecords)) ||
		    memcmp(header, expected, input.taken) != 0) {
			return FreshResult::failure(FreshStatus::CorruptData, "invalid journal page header");
		}
		if (input.taken < sizeof(header)) {
			incomplete = true;
			break;
		}

		// Hold at most one page. No operation, including a delete or stream
		// eviction, reaches the model until the entire page is committed.
		std::unique_ptr<FreshPendingRecord[]> page(new (std::nothrow) FreshPendingRecord[count]);
		if (!page) return FreshResult::failure(FreshStatus::OutOfMemory, "failed to allocate journal page");
		size_t pageBytes = 0;
		size_t replayBytes = 0;
		for (uint8_t index = 0; index < count; ++index) {
			FreshPendingRecord &record = page[index];
			uint8_t frame[FreshJournalHeaderSize] = {};
			if (!input.read(frame, sizeof(frame))) return readFailure("record header");
			const uint32_t size = FreshJournal::get32(frame + 4);
			const uint32_t payloadCRC = FreshJournal::get32(frame + 8);
			if (input.taken >= 4 &&
			    (!FreshParseJournalOp(frame[3], record.op) ||
			     (record.op == FreshJournalOp::Append) != (state->type == FreshModelType::Stream))) {
				return FreshResult::failure(FreshStatus::CorruptData, "invalid journal operation");
			}
			pageCRC = FreshJournal::recordHeader(expected, index, record.op, size, payloadCRC, pageCRC);
			if (memcmp(frame, expected, input.taken) != 0 || (input.taken >= 8 && size == 0) ||
			    size > FreshMaxPersistedPayloadBytes || size > _config.maxJournalRecordBytes ||
			    (count > 1 && size > FreshBackgroundJournalBytes - pageBytes)) {
				return FreshResult::failure(FreshStatus::CorruptData, "invalid journal record header");
			}
			if (input.taken < sizeof(frame)) {
				incomplete = true;
				break;
			}

			FreshBuffer payload;
			FreshResult allocation = FreshAllocateBuffer(
			    payload, std::min<size_t>(size, input.remaining), "journal payload",
			    FreshAllocationCategory::JournalPayload
			);
			if (!allocation) return allocation;
			if (!input.read(payload.data(), size)) return readFailure("payload");
			if (input.taken < size) {
				if (FreshJournal::containsCommit(payload)) {
					return FreshResult::failure(FreshStatus::CorruptData, "commit inside short journal record");
				}
				incomplete = true;
				break;
			}
			if (FreshCRC32(payload.data(), payload.size()) != payloadCRC) {
				return FreshResult::failure(FreshStatus::CorruptData, "journal payload checksum mismatch");
			}
			FreshResult decoded = FreshJournal::decode(payload, record, previous, _config.memory.allocation);
			if (!decoded) return decoded;
			previous = record.sequence;
			pageBytes += size;
			if (record.sequence > state->checkpointSequence) replayBytes += size;
			if (++recordsSinceYield >= 32 || static_cast<uint32_t>(millis() - lastYield) >= 10) {
				delay(1);
				lastYield = millis();
				recordsSinceYield = 0;
			}
		}
		if (incomplete) break;

		uint8_t marker[FreshJournal::CommitSize];
		FreshJournal::commitMarker(expected, pageCRC);
		if (!input.read(marker, sizeof(marker))) return readFailure("commit marker");
		if (memcmp(marker, expected, input.taken) != 0) {
			return FreshResult::failure(FreshStatus::CorruptData, "invalid journal commit marker");
		}
		if (input.taken < sizeof(marker)) {
			incomplete = true;
			break;
		}
		if (replayBytes > SIZE_MAX - state->bytesSinceSnapshot) {
			return FreshResult::failure(FreshStatus::CorruptData, "journal byte counter overflow");
		}
		for (uint8_t index = 0; index < count; ++index) {
			const auto &record = page[index];
			if (record.sequence <= state->checkpointSequence) {
				cleanup = true;
				continue;
			}
			FreshResult applied = applyRecord(state, record);
			if (!applied) return applied;
			++state->recordsSinceSnapshot;
		}
		state->bytesSinceSnapshot += replayBytes;
		if (advanceSequence) _nextPendingSequence = std::max(_nextPendingSequence, previous + 1);
	}
	FreshResult closed = file.close();
	if (!closed) return closed;
	if (incomplete || cleanup) state->snapshotRequired = true;
	if (incomplete) state->degraded = true;
	return FreshLoadResult(
	    incomplete ? FreshLoadStatus::LoadedWithRecoveredJournal : FreshLoadStatus::LoadedOk,
	    incomplete ? "ignored incomplete journal page" : "journal loaded"
	);
}

FreshResult Fresh::loadModel(
    const std::shared_ptr<FreshModel::State> &state, FreshModelLoadInfo &info
) {
	FreshResult snapshotResult = loadSnapshot(state);
	info.snapshotStatus = snapshotResult.status;
	info.snapshotMessage = snapshotResult.message;
	if (!snapshotResult) {
		// Journals are deltas. Even a perfectly valid journal cannot establish
		// completeness when its checkpoint is absent or unreadable.
		bool exists = false;
		auto probe = FreshFS.exists(modelFile(state->storageId, FreshJournalFile).c_str(), exists);
		info.journalStatus = probe.status;
		info.journalMessage = !probe ? probe.message : exists ? "journal skipped: missing baseline" : "journal not found";
		return snapshotResult;
	}
	FreshResult journalResult = loadJournal(state);
	info.journalStatus = journalResult.status;
	info.journalMessage = journalResult.message;
	if (!journalResult) return journalResult;
	FreshLoadStatus status = FreshLoadStatusFromResult(journalResult);
	const char *message = "model loaded";
	if (status == FreshLoadStatus::LoadedWithRecoveredJournal) {
		message = "model loaded with recovered journal";
	} else if (FreshLoadStatusFromResult(snapshotResult) == FreshLoadStatus::LoadedWithCorruptSnapshot) {
		status = FreshLoadStatus::LoadedWithCorruptSnapshot;
		message = "model loaded with recovered snapshot slot";
	}
	state->hasDurableBaseline = true;
	state->snapshotRequired = state->snapshotRequired || status == FreshLoadStatus::LoadedWithCorruptSnapshot;
	state->durableSequence = state->lastSequence;
	state->dirty = state->snapshotRequired;
	state->pending.clear();
	state->degraded = status != FreshLoadStatus::LoadedOk;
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
		if (state.quarantined) return false;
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
				FreshResult space = checkFreeSpace(pendingBytes + pending.size() * FreshJournalHeaderSize +
				                                  FreshJournal::PageSize + FreshJournal::CommitSize);
				if (!space) return space;
				written = FreshWriteJournalPage(model, report, _config.maxJournalRecordBytes,
				                                _config.maxJournalBytes, repair);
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
			if (paged || repair) break;
		}

		std::vector<FreshDocument> documents;
		{
			FreshLock lock(*_mutex);
			if (stale(model, *state)) return FreshResult::success();
			if (paged && !state->checkpointRetry.ready(millis())) {
				if (repair) state->snapshotRequired = true;
				return FreshResult::success();
			}
			if (!repair && !needsCheckpoint(*state)) return FreshResult::success();
			model.checkpointSequence = repair ? state->lastSequence : state->durableSequence;
			if (repair) FreshCaptureSnapshotDocuments(*state, documents);
		}
		describe(FreshSyncStage::Preflight, FreshSyncPayload::Snapshot, model.name, model.maxSnapshotBytes);
		bool snapshotWritten = false;

		FreshResult checkpoint = [&]() -> FreshResult {
			if (!repair) {
				// Replay into private state without updating the live sequence allocator.
				auto replay = std::make_shared<FreshModel::State>(_config.memory.allocation);
				replay->storageId = model.storageId;
				replay->type = model.type;
				FreshResult result = loadSnapshot(replay, false);
				if (!result) {
					return result;
				}
				result = loadJournal(replay, false);
				if (!result) {
					return result;
				}
				if (FreshLoadStatusFromResult(result) == FreshLoadStatus::LoadedWithRecoveredJournal ||
				    replay->lastSequence != model.checkpointSequence) {
					return FreshResult::failure(FreshStatus::CorruptData, "checkpoint replay did not reach a clean durable sequence");
				}
				FreshCaptureSnapshotDocuments(*replay, documents);
			}
			FreshResult result = FreshBuildSnapshot(model, documents, report);
			if (!result) return result;
			result = checkFreeSpace(2 * (FreshSlotHeaderSize + measureMsgPack(model.snapshot) +
			                             32 + 64 * model.segmentPlan.ranges.size()));
			if (!result) return result;
			report.stage = FreshSyncStage::SnapshotWrite;
			return FreshWriteSnapshotBatch(model, documents, snapshotWritten, report);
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
				state->snapshotRequired = state->snapshotRequired || repair || snapshotWritten;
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
			    const auto state = std::static_pointer_cast<FreshModel::State>(model.state);
				return model.dropped || state->quarantined || state->hasDurableBaseline;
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
		result = checkFreeSpace(2 * (FreshSlotHeaderSize + bytes));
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
			// Both manifest slots have already been published without this model.
			// Release its name and quarantine state even if removing the old
			// directory fails; any leftover directory remains an orphan for GC.
			auto found = _models.find(model.name);
			if (found != _models.end() && found->second == state) {
				if (state->quarantined) {
					auto &loads = _diagnostics.modelLoads;
					auto load = std::find_if(loads.begin(), loads.end(), [&](const FreshModelLoadInfo &info) {
						return info.status == FreshLoadStatus::Quarantined &&
						    info.modelName == model.name && info.storageId == model.storageId;
					});
					if (load != loads.end()) {
						loads.erase(load);
						if (_diagnostics.degradedModelCount) --_diagnostics.degradedModelCount;
					}
				}
				_models.erase(found);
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
