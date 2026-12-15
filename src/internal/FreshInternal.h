#pragma once

#include "../Fresh.h"
#include "FreshBuffer.h"
#include "FreshMemory.h"
#include "FreshMutex.h"

#if defined(__XTENSA__)
#include <freertos/portmacro.h>
#endif

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

constexpr uint32_t FreshJournalMagic = 0x4c4a5246; // FRJL
constexpr uint16_t FreshJournalVersion = 4;
constexpr size_t FreshJournalHeaderSize = 4 + 2 + 1 + 1 + 4 + 4;
constexpr uint32_t FreshSlotMagic = 0x544c5346; // FSLT
constexpr uint16_t FreshSlotVersion = 2;
constexpr uint32_t FreshManifestVersion = 5;
constexpr uint32_t FreshSnapshotVersion = 5;
constexpr uint32_t FreshBackupVersion = 2;
constexpr size_t FreshSlotHeaderSize = 4 + 2 + 8 + 4 + 4;
constexpr size_t FreshMaxPersistedPayloadBytes = 1024 * 1024;
constexpr size_t FreshMaxBackupBufferBytes = 1024 * 1024;
constexpr const char *FreshManifestFile = "manifest";
constexpr const char *FreshSnapshotFile = "snapshot";
constexpr const char *FreshJournalFile = "journal.log";

// CRC-32/ISO-HDLC. Backup containers retain their existing wire checksums.
inline uint32_t FreshCRC32(const uint8_t *data, size_t length, uint32_t previous = 0) {
	uint32_t crc = ~previous;
	while (length--) {
		crc ^= *data++;
		for (unsigned bit = 0; bit < 8; ++bit) {
			crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
		}
	}
	return ~crc;
}

// Bind the generation to the contents before trusting it for slot selection.
inline uint32_t FreshSlotCRC(uint64_t generation, const uint8_t *data, size_t length) {
	uint8_t header[12];
	for (unsigned i = 0; i < 8; ++i) header[i] = static_cast<uint8_t>(generation >> (8 * i));
	for (unsigned i = 0; i < 4; ++i) header[8+i] = static_cast<uint8_t>(length >> (8 * i));
	return FreshCRC32(data, length, FreshCRC32(header, sizeof(header)));
}

enum class FreshJournalOp : uint8_t {
	Create = 1,
	Update = 2,
	Delete = 3,
	Append = 4,
};

// Published records are immutable. Persistence and readers can retain a record
// across a concurrent replacement or removal without copying its JSON.
class FreshDocument {
  public:
	FreshDocument() = default;
	FreshDocument(const FreshDocument &other) noexcept : _storage(other._storage) {
		if (_storage) _storage->retain();
	}
	FreshDocument(FreshDocument &&other) noexcept : _storage(std::exchange(other._storage, nullptr)) {
	}
	FreshDocument &operator=(FreshDocument other) noexcept {
		std::swap(_storage, other._storage);
		return *this;
	}
	~FreshDocument() {
		if (_storage && _storage->release()) {
			std::destroy_at(_storage);
			FreshDeallocate(_storage);
		}
	}

	[[nodiscard]] FreshResult assign(JsonDocument &&doc, Strata::Placement placement) {
		void *memory = FreshAllocate(sizeof(Storage), placement, FreshAllocationCategory::Record);
		if (!memory) return FreshResult::failure(FreshStatus::OutOfMemory, "record storage");
		FreshDocument record;
		record._storage = std::construct_at(static_cast<Storage *>(memory), std::move(doc));
		*this = std::move(record);
		return FreshResult::success();
	}

	const JsonDocument &operator*() const { return _storage->doc; }

	template <typename T>
	T as() const { return _storage->doc.as<T>(); }

  private:
	struct Storage {
		explicit Storage(JsonDocument &&document) : doc(std::move(document)) {
		}

		void retain() noexcept {
#if defined(__XTENSA__)
			portENTER_CRITICAL(&ownersMux);
			++owners;
			portEXIT_CRITICAL(&ownersMux);
#else
			owners.fetch_add(1, std::memory_order_relaxed);
#endif
		}

		bool release() noexcept {
#if defined(__XTENSA__)
			portENTER_CRITICAL(&ownersMux);
			const bool last = --owners == 0;
			portEXIT_CRITICAL(&ownersMux);
			return last;
#else
			return owners.fetch_sub(1, std::memory_order_acq_rel) == 1;
#endif
		}

#if defined(__XTENSA__)
		// Native Xtensa atomics cannot target PSRAM. All records share this lock.
		static inline portMUX_TYPE ownersMux = portMUX_INITIALIZER_UNLOCKED;
		unsigned owners = 1;
#else
#if defined(CONFIG_IDF_TARGET_ESP32P4)
		static_assert(std::atomic<unsigned>::is_always_lock_free);
#endif
		std::atomic<unsigned> owners{1};
#endif
		const JsonDocument doc;
	};

	Storage *_storage = nullptr;
};

struct FreshPendingRecord {
	FreshJournalOp op = FreshJournalOp::Create;
	uint64_t sequence = 0;
	size_t preparedJournalBytes = 0; // transient preflight only; never serialized
	std::string id;
	FreshDocument doc;
	size_t maxEntries = 0;
};

// Journal records are prepared outside Fresh's database mutex. Their global
// sequences are finalized at the RAM commit boundary.
inline size_t FreshMessagePackSequenceBytes(uint64_t value) {
    if (value <= 0x7f) return 1;
    if (value <= 0xff) return 2;
    if (value <= 0xffff) return 3;
    if (value <= 0xffffffffULL) return 5;
    return 9;
}

inline FreshResult FreshCheckJournalSequenceRange(uint64_t next, size_t count) {
    if (count == 0) return FreshResult::success();
    if (next == UINT64_MAX || static_cast<uint64_t>(count) > UINT64_MAX - next) {
        return FreshResult::failure(FreshStatus::InternalError, "pending sequence overflow");
    }
    return FreshResult::success();
}

inline FreshResult FreshCheckPreparedJournalSize(
    const FreshPendingRecord &record, uint64_t sequence, size_t limit
) {
    if (record.preparedJournalBytes == 0 || record.sequence == 0 ||
        record.preparedJournalBytes < FreshMessagePackSequenceBytes(record.sequence) ||
        sequence == 0 || sequence == UINT64_MAX) {
        return FreshResult::failure(FreshStatus::InternalError, "invalid prepared journal record");
    }
    const size_t actualBytes =
        record.preparedJournalBytes - FreshMessagePackSequenceBytes(record.sequence) +
        FreshMessagePackSequenceBytes(sequence);
    if (actualBytes > limit) {
        return FreshResult::failure(
            FreshStatus::SizeLimitExceeded, "journal record exceeds configured size limit"
        );
    }
    return FreshResult::success();
}

struct FreshSlotReadResult {
	FreshResult result = FreshResult::success("slot missing");
	JsonDocument payload;
	uint64_t generation = 0;
	bool hadCorruptSlot = false;
	bool hadValidSlot = false;
	bool missing = true;
};

struct FreshSyncRetry {
	uint32_t startedAt = 0;
	uint32_t delayMs = 0;

	bool ready(uint32_t now) const { return now - startedAt >= delayMs; }

	void fail(uint32_t intervalMs) {
		startedAt = millis();
		const uint32_t ceiling = intervalMs > 60000U ? intervalMs : 60000U;
		delayMs = delayMs == 0 ? intervalMs
		    : static_cast<uint32_t>(std::min<uint64_t>(2ULL * delayMs, ceiling));
	}
};

struct FreshModel::State {
	using RecordIndex = std::map<
	    std::string, FreshDocument, std::less<std::string>,
	    Strata::Allocator<std::pair<const std::string, FreshDocument>>
	>;

	explicit State(Strata::Placement placement) : docs(RecordIndex::allocator_type{placement}) {}

	std::string name;
	std::string storageId;
	FreshModelType type = FreshModelType::General;
	RecordIndex docs;
	std::deque<FreshDocument> streamEntries;
	std::deque<FreshPendingRecord> pending;
	FreshResultValidator validator;
	bool dirty = false;
	bool dropped = false;
	bool degraded = false;
	bool quarantined = false;
	bool snapshotRequired = false;
	bool hasDurableBaseline = false;
	FreshSyncRetry journalRetry;
	FreshSyncRetry checkpointRetry;
	uint64_t durableSequence = 0;
	uint32_t recordsSinceSnapshot = 0;
	size_t bytesSinceSnapshot = 0;
	uint64_t checkpointSequence = 0;
	uint64_t lastSequence = 0;
	uint64_t revision = 1;
	uint32_t storageEpoch = 0;
};

struct FreshBackupModelSnapshot {
	std::shared_ptr<FreshModel::State> state;
	std::string name;
	FreshModelType type = FreshModelType::General;
	uint64_t revision = 0;
	uint64_t recordCount = 0;
};

struct FreshBackupPlan {
	std::vector<FreshBackupModelSnapshot> models;
	uint64_t databaseRevision = 0;
	uint64_t recordCount = 0;
	uint64_t totalBytes = 0;
};

struct FreshBackupRuntimeState {
	FreshBuffer buffer;
	FreshBackupOptions options;
	size_t head = 0;
	size_t tail = 0;
	size_t used = 0;
	size_t progress = 0;
	size_t total = 0;
	size_t lastProgressEvent = 0;
	bool requested = false;
	bool running = false;
	bool done = false;
	bool cancelled = false;
	FreshBackupState state = FreshBackupState::NotRunning;
	FreshResult result = FreshResult::failure(FreshStatus::BackupNotRunning, "backup not running");
	FreshMutex mutex;
};

inline FreshResult FreshJsonAllocationFailure(const char *label) {
	std::string message = "failed to construct ";
	message += label != nullptr ? label : "json";
	return FreshResult::failure(FreshStatus::OutOfMemory, message.c_str());
}

template <typename TTarget, typename TValue>
FreshResult FreshJsonSet(
    TTarget target,
    const TValue &value,
    JsonDocument &document,
    const char *label
) {
	using Value = std::decay_t<TValue>;
	if constexpr (std::is_integral_v<Value>) {
		if (label != nullptr && strcmp(label, "journal sequence") == 0) {
			const uint64_t sequence = static_cast<uint64_t>(value);
			if (sequence == 0 || sequence == std::numeric_limits<uint64_t>::max()) {
				return FreshResult::failure(
				    FreshStatus::InternalError,
				    "journal sequence is exhausted"
				);
			}
		}
	}
	if (!target.set(value) || document.overflowed()) {
		return FreshJsonAllocationFailure(label);
	}
	return FreshResult::success();
}

template <typename TTarget>
FreshResult FreshJsonCreateArray(
    TTarget target,
    JsonDocument &document,
    JsonArray &array,
    const char *label
) {
	array = target.template to<JsonArray>();
	if (array.isNull() || document.overflowed()) {
		return FreshJsonAllocationFailure(label);
	}
	return FreshResult::success();
}

inline FreshResult FreshJsonAdd(
    JsonArray array,
    JsonVariantConst value,
    JsonDocument &document,
    const char *label
) {
	if (!array.add(value) || document.overflowed()) {
		return FreshJsonAllocationFailure(label);
	}
	return FreshResult::success();
}

inline FreshResult FreshJsonAddObject(
    JsonArray array,
    JsonDocument &document,
    JsonObject &object,
    const char *label
) {
	object = array.add<JsonObject>();
	if (object.isNull() || document.overflowed()) {
		return FreshJsonAllocationFailure(label);
	}
	return FreshResult::success();
}

uint32_t FreshChecksum(const uint8_t *data, size_t length);
void FreshWriteU16(Print &output, uint16_t value);
void FreshWriteU32(Print &output, uint32_t value);
void FreshWriteU64(Print &output, uint64_t value);
bool FreshReadU16(Stream &input, uint16_t &value);
bool FreshReadU32(Stream &input, uint32_t &value);
bool FreshReadU64(Stream &input, uint64_t &value);
std::string FreshJoinPath(const std::string &base, const std::string &name);
bool FreshIsValidName(const char *name);
const char *FreshModelTypeToString(FreshModelType type);
FreshModelType FreshModelTypeFromString(const char *type);
bool FreshParseJournalOp(uint8_t value, FreshJournalOp &op);
const char *FreshJournalOpToString(FreshJournalOp op);
std::string FreshMakeId();
FreshResult FreshCloneJson(
    JsonDocument &target,
    JsonVariantConst source,
    const char *label,
    Strata::Placement placement
);
inline FreshResult FreshCloneJson(JsonDocument &target, JsonVariantConst source, const char *label) {
	return FreshCloneJson(target, source, label, Strata::Placement::PreferExternal);
}
FreshResult FreshCopyJson(
    JsonDocument &target,
    const JsonDocument &source,
    const char *label,
    Strata::Placement placement
);
inline FreshResult FreshCopyJson(
    JsonDocument &target,
    const JsonDocument &source,
    const char *label = "json"
) {
	return FreshCopyJson(target, source, label, Strata::Placement::PreferExternal);
}
// The caller must detach patch strings before merging into a retained document.
FreshResult FreshMergePatch(JsonDocument &target, const JsonDocument &patch);
FreshResult FreshValidateJsonDocument(const JsonDocument &document, const char *label);
FreshResult FreshNextRevision(uint64_t current, uint64_t &next, const char *label);
FreshResult FreshRemoveDirectoryTree(FreshStorage &storage, const std::string &path);
