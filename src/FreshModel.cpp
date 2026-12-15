#include "Fresh.h"
#include "internal/FreshInternal.h"
#include "internal/FreshMemory.h"

#include "internal/FreshStorageContext.h"

#define FreshFS FreshCurrentFileSystem()

#include <limits>
#include <utility>

namespace {

struct FreshDocumentSnapshot {
	std::string id;
	FreshDocument doc;
};

} // namespace

FreshResult FreshModel::FreshBuildJournalRecord(
    Fresh &owner,
    FreshPendingRecord &record,
    size_t maxJournalRecordBytes
) const {
    // Preparation is performed once, before the RAM commit boundary.
    record.preparedJournalBytes = 0;
    JsonDocument recordDoc(&FreshJsonAllocator());
    FreshResult result = owner.recordToJson(record, recordDoc);
    if (!result) return result;

    const size_t bytes = measureMsgPack(recordDoc);
    result = owner.checkPayloadSize(bytes, maxJournalRecordBytes, "journal record");
    if (!result) return result;

    record.preparedJournalBytes = bytes;
    return FreshResult::success();
}

FreshModel::FreshModel(Fresh *owner, std::shared_ptr<State> state) : _owner(owner), _state(state) {
}

FreshResult FreshModel::validateLocked(
    bool requireType,
    FreshModelType requiredType,
    const char *unsupportedMessage
) const {
	if (_owner == nullptr || _state == nullptr) {
		return FreshResult::failure(FreshStatus::InvalidModel, "invalid model");
	}
	if (!_owner->_initialized || _owner->_lifecycle == Fresh::Lifecycle::Uninitialized ||
	    _owner->_lifecycle == Fresh::Lifecycle::Stopped) {
		return FreshResult::failure(FreshStatus::NotInitialized, "database not initialized");
	}
	if (_owner->_stopping || _owner->_lifecycle != Fresh::Lifecycle::Running) {
		return FreshResult::failure(FreshStatus::Busy, "database is stopping");
	}
	if (_state->quarantined) {
		return FreshResult::failure(FreshStatus::CorruptData, "model is quarantined");
	}
	if (_state->dropped) {
		return FreshResult::failure(FreshStatus::InvalidModel, "model was dropped");
	}
	if (requireType && _state->type != requiredType) {
		return FreshResult::failure(FreshStatus::UnsupportedOperation, unsupportedMessage);
	}
	return FreshResult::success();
}

FreshModel::operator bool() const {
	if (_owner == nullptr || _state == nullptr) {
		return false;
	}
	FreshLock lock(*_owner->_mutex);
	return lock && static_cast<bool>(validateLocked());
}

std::string FreshModel::name() const {
	if (_owner == nullptr || _state == nullptr) {
		return {};
	}
	FreshLock lock(*_owner->_mutex);
	if (!lock || !validateLocked()) {
		return {};
	}
	return _state->name;
}

FreshModelType FreshModel::type() const {
	if (_owner == nullptr || _state == nullptr) {
		return FreshModelType::General;
	}
	FreshLock lock(*_owner->_mutex);
	if (!lock || !validateLocked()) {
		return FreshModelType::General;
	}
	return _state->type;
}

FreshResult FreshModel::setValidator(FreshBoolValidator validator) {
	FreshResultValidator wrapped = [validator](const JsonDocument &doc) {
		if (!validator || validator(doc)) {
			return FreshValidationResult{.result = true, .message = "ok"};
		}
		return FreshValidationResult{.result = false, .message = "validation failed"};
	};
	return setValidator(std::move(wrapped));
}

FreshResult FreshModel::setValidator(FreshResultValidator validator) {
	if (_owner == nullptr || _state == nullptr) {
		return FreshResult::failure(FreshStatus::InvalidModel, "invalid model");
	}
	FreshLock lock(*_owner->_mutex);
	if (!lock) {
		return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
	}
	FreshResult valid = validateLocked();
	if (!valid) {
		return valid;
	}
	uint64_t nextRevision = 0;
	FreshResult revisionResult = FreshNextRevision(_state->revision, nextRevision, "model revision");
	if (!revisionResult) {
		return revisionResult;
	}
	_state->validator = std::move(validator);
	_state->revision = nextRevision;
	return FreshResult::success("validator set");
}

FreshResult FreshModel::create(JsonDocument &doc) {
	if (_owner == nullptr || _state == nullptr) {
		return FreshResult::failure(FreshStatus::InvalidModel, "invalid model");
	}
	if (!doc.is<JsonObjectConst>()) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "document must be an object");
	}

	const uint64_t time = _owner->now();
	std::string id;
	uint64_t capturedRevision = 0;
	FreshResultValidator validator;
	{
		FreshLock lock(*_owner->_mutex);
		if (!lock) {
			return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
		}
		FreshResult valid = validateLocked(
		    true,
		    FreshModelType::General,
		    "create is only valid for general models"
		);
		if (!valid) return valid;

		id = doc["_id"] | "";
		if (id.empty() || _state->docs.find(id) != _state->docs.end()) {
			do {
				id = FreshMakeId();
			} while (_state->docs.find(id) != _state->docs.end());
		}
		capturedRevision = _state->revision;
		validator = _state->validator;
	}

	JsonDocument candidate(&FreshJsonAllocator());
	FreshResult result = FreshCloneJson(candidate, doc.as<JsonVariantConst>(), "document");
	if (!result) return result;
	result = FreshJsonSet(candidate["_id"], id, candidate, "document id");
	if (!result) return result;
	result = FreshJsonSet(candidate["createdAt"], time, candidate, "document createdAt");
	if (!result) return result;
	result = FreshJsonSet(candidate["updatedAt"], time, candidate, "document updatedAt");
	if (!result) return result;
	result = _owner->checkPayloadSize(
	    measureMsgPack(candidate),
	    _owner->_config.maxDocumentBytes,
	    "document"
	);
	if (!result) return result;
	if (validator) {
		FreshValidationResult validation = validator(candidate);
		if (!validation) {
			return FreshResult::failure(FreshStatus::ValidationFailed, validation.message.c_str());
		}
	}

	JsonDocument resultDoc;
	result = FreshCloneJson(resultDoc, candidate.as<JsonVariantConst>(), "result document");
	if (!result) return result;
	JsonDocument callerDoc;
	result = FreshCloneJson(callerDoc, candidate.as<JsonVariantConst>(), "caller document");
	if (!result) return result;

	FreshPendingRecord record;
	record.op = FreshJournalOp::Create;
	record.sequence = 1; // placeholder sequence
	record.id = id;
	result = record.doc.assign(std::move(candidate), _owner->_config.memory.allocation);
	if (!result) return result;
	result = FreshBuildJournalRecord(*_owner, record, _owner->_config.maxJournalRecordBytes);
	if (!result) return result;

	FreshEvent event;
	{
		FreshLock lock(*_owner->_mutex);
		if (!lock) {
			return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
		}
		FreshResult valid = validateLocked(
		    true,
		    FreshModelType::General,
		    "create is only valid for general models"
		);
		if (!valid) return valid;
		if (_state->revision != capturedRevision ||
		    _state->docs.find(id) != _state->docs.end()) {
			return FreshResult::failure(FreshStatus::Busy, "model changed while validator was running");
		}
		const uint64_t commitSequence = _owner->_nextPendingSequence;
		FreshResult sequenceCheck = FreshCheckJournalSequenceRange(commitSequence, 1);
		if (!sequenceCheck) return sequenceCheck;
		sequenceCheck = FreshCheckPreparedJournalSize(
			record, commitSequence, _owner->_config.maxJournalRecordBytes
		);
		if (!sequenceCheck) return sequenceCheck;
		uint64_t nextRevision = 0;
		result = FreshNextRevision(_state->revision, nextRevision, "model revision");
		if (!result) return result;

		record.sequence = _owner->_nextPendingSequence++;
		_state->lastSequence = record.sequence;
		_state->docs[id] = record.doc;
		_state->pending.push_back(std::move(record));
		_state->dirty = true;
		_state->revision = nextRevision;
		doc = std::move(callerDoc);

		result = FreshResult::success("document created", 1);
		result.doc = std::move(resultDoc);
		event = {
		    .type = FreshEventType::DocumentCreated,
		    .modelName = _state->name,
		    .documentId = id,
		    .affectedCount = 1,
		    .result = result
		};
	}
	_owner->emitEvent(event);
	return result;
}

FreshResult FreshModel::append(JsonDocument &doc) {
	return append(doc, FreshStreamAppendOptions());
}

FreshResult FreshModel::append(JsonDocument &doc, const FreshStreamAppendOptions &options) {
	if (_owner == nullptr || _state == nullptr) {
		return FreshResult::failure(FreshStatus::InvalidModel, "invalid model");
	}

	uint64_t capturedRevision = 0;
	{
		FreshLock lock(*_owner->_mutex);
		if (!lock) return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
		FreshResult valid = validateLocked(
		    true,
		    FreshModelType::Stream,
		    "append is only valid for stream models"
		);
		if (!valid) return valid;
		capturedRevision = _state->revision;
	}

	JsonDocument stored;
	FreshResult result = FreshCloneJson(stored, doc.as<JsonVariantConst>(), "stream entry");
	if (!result) return result;
	result = _owner->checkPayloadSize(
	    measureMsgPack(stored),
	    _owner->_config.maxDocumentBytes,
	    "stream entry"
	);
	if (!result) return result;
	JsonDocument callerDoc;
	result = FreshCloneJson(callerDoc, stored.as<JsonVariantConst>(), "caller stream entry");
	if (!result) return result;

	FreshPendingRecord record;
	record.op = FreshJournalOp::Append;
	record.sequence = 1; // placeholder sequence
	record.maxEntries = options.maxEntries;
	result = record.doc.assign(std::move(stored), _owner->_config.memory.allocation);
	if (!result) return result;
	result = FreshBuildJournalRecord(*_owner, record, _owner->_config.maxJournalRecordBytes);
	if (!result) return result;

	FreshEvent event;
	{
		FreshLock lock(*_owner->_mutex);
		if (!lock) return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
		FreshResult valid = validateLocked(
		    true,
		    FreshModelType::Stream,
		    "append is only valid for stream models"
		);
		if (!valid) return valid;
		if (_state->revision != capturedRevision) {
			return FreshResult::failure(FreshStatus::Busy, "model changed while append was being prepared");
		}
		const uint64_t commitSequence = _owner->_nextPendingSequence;
		FreshResult sequenceCheck = FreshCheckJournalSequenceRange(commitSequence, 1);
		if (!sequenceCheck) return sequenceCheck;
		sequenceCheck = FreshCheckPreparedJournalSize(
			record, commitSequence, _owner->_config.maxJournalRecordBytes
		);
		if (!sequenceCheck) return sequenceCheck;
		uint64_t nextRevision = 0;
		result = FreshNextRevision(_state->revision, nextRevision, "model revision");
		if (!result) return result;

		record.sequence = _owner->_nextPendingSequence++;
		_state->streamEntries.push_back(record.doc);
		while (options.maxEntries > 0 && _state->streamEntries.size() > options.maxEntries) {
			_state->streamEntries.pop_front();
		}
		_state->lastSequence = record.sequence;
		_state->pending.push_back(std::move(record));
		_state->dirty = true;
		_state->revision = nextRevision;
		doc = std::move(callerDoc);

		result = FreshResult::success("stream entry appended", 1);
		event = {
		    .type = FreshEventType::StreamAppended,
		    .modelName = _state->name,
		    .affectedCount = 1,
		    .result = result
		};
	}
	_owner->emitEvent(event);
	return result;
}

FreshResult FreshModel::findById(const char *id) const {
	if (id == nullptr) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "id is required");
	}
	return findById(std::string(id));
}

FreshResult FreshModel::findById(const std::string &id) const {
	if (_owner == nullptr || _state == nullptr) {
		return FreshResult::failure(FreshStatus::InvalidModel, "invalid model");
	}
	FreshLock lock(*_owner->_mutex);
	if (!lock) return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
	FreshResult valid = validateLocked(
	    true,
	    FreshModelType::General,
	    "findById is only valid for general models"
	);
	if (!valid) return valid;
	auto found = _state->docs.find(id);
	if (found == _state->docs.end()) {
		return FreshResult::failure(FreshStatus::DocumentNotFound, "document not found");
	}
	FreshResult result = FreshResult::success("document found", 1);
	FreshResult cloneResult = FreshCloneJson(result.doc, found->second.as<JsonVariantConst>(), "result document");
	return cloneResult ? result : cloneResult;
}

FreshResult FreshModel::find(FreshPredicate predicate, bool stopAtFirst) const {
	if (_owner == nullptr || _state == nullptr) {
		return FreshResult::failure(FreshStatus::InvalidModel, "invalid model");
	}
	if (!predicate) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "predicate is required");
	}

	std::vector<FreshDocument> snapshot;
	{
		FreshLock lock(*_owner->_mutex);
		if (!lock) return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
		FreshResult valid = validateLocked(
		    true,
		    FreshModelType::General,
		    "find is only valid for general models"
		);
		if (!valid) return valid;
		snapshot.reserve(_state->docs.size());
		for (const auto &entry : _state->docs) {
			snapshot.push_back(entry.second);
		}
	}

	JsonDocument resultDoc(&FreshJsonAllocator());
	JsonArray array = resultDoc.to<JsonArray>();
	if (array.isNull() || resultDoc.overflowed()) {
		return FreshJsonAllocationFailure("find result");
	}
	size_t affectedCount = 0;
	for (const FreshDocument &entry : snapshot) {
		if (!predicate(*entry)) continue;
		FreshResult addResult = FreshJsonAdd(
		    array,
		    entry.as<JsonVariantConst>(),
		    resultDoc,
		    "find result"
		);
		if (!addResult) return addResult;
		affectedCount++;
		if (stopAtFirst) break;
	}
	resultDoc.shrinkToFit();
	FreshResult result = FreshResult::success(
	    affectedCount == 0 ? "no documents found" : "documents found",
	    affectedCount
	);
	result.doc = std::move(resultDoc);
	return result;
}

FreshResult FreshModel::updateById(const char *id, const JsonDocument &patch, FreshReturn returnMode) {
	if (id == nullptr) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "id is required");
	}
	return updateById(std::string(id), patch, returnMode);
}

FreshResult FreshModel::updateById(
    const std::string &id,
    const JsonDocument &patch,
    FreshReturn returnMode
) {
    if (_owner == nullptr || _state == nullptr) {
        return FreshResult::failure(FreshStatus::InvalidModel, "invalid model");
    }
    if (id.empty()) {
        return FreshResult::failure(FreshStatus::InvalidArgument, "id is required");
    }
    const FreshResult validPatch = FreshValidateJsonDocument(patch, "update patch");
    if (!validPatch) return validPatch;
    if (!patch.is<JsonObjectConst>()) {
        return FreshResult::failure(FreshStatus::InvalidArgument, "patch must be an object");
    }
    // AllDocs explicitly asks to materialize the complete model. Preserve that
    // contract through the predicate implementation; the normal ID paths do not.
    if (returnMode == FreshReturn::AllDocs) {
        return updateOne(
            [id](const JsonDocument &doc) {
                const char *docId = doc["_id"] | "";
                return id == docId;
            },
            patch,
            returnMode
        );
    }

    const uint64_t updateTime = _owner->now();
    uint64_t capturedRevision = 0;
    FreshResultValidator validator;
    JsonDocument candidate(&FreshJsonAllocator());
    {
        FreshLock lock(*_owner->_mutex);
        if (!lock) return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
        FreshResult valid = validateLocked(
            true, FreshModelType::General, "update is only valid for general models"
        );
        if (!valid) return valid;
        const auto found = _state->docs.find(id);
        if (found == _state->docs.end()) {
            // Preserve updateOne() semantics for absent IDs.
            return FreshResult::success("no documents updated", 0);
        }
        FreshResult clone = FreshCloneJson(
            candidate, found->second.as<JsonVariantConst>(), "update target"
        );
        if (!clone) return clone;
        capturedRevision = _state->revision;
        validator = _state->validator;
    }

    // A JSON variant copy preserves linked strings. Detach from the caller
    // before retaining the merged document in the live model and journal.
    JsonDocument ownedPatch(&FreshJsonAllocator());
    FreshResult result = FreshCloneJson(ownedPatch, patch.as<JsonVariantConst>(), "update patch");
    if (!result) return result;
    result = FreshMergePatch(candidate, ownedPatch);
    if (!result) return result;
    ownedPatch.clear();
    result = FreshJsonSet(candidate["_id"], id, candidate, "document id");
    if (!result) return result;
    result = FreshJsonSet(candidate["updatedAt"], updateTime, candidate, "updatedAt");
    if (!result) return result;
    result = _owner->checkPayloadSize(
        measureMsgPack(candidate), _owner->_config.maxDocumentBytes, "document"
    );
    if (!result) return result;
    if (validator) {
        FreshValidationResult validation = validator(candidate);
        if (!validation) {
            return FreshResult::failure(FreshStatus::ValidationFailed, validation.message.c_str());
        }
    }

    FreshPendingRecord record;
    record.op = FreshJournalOp::Update;
    record.sequence = 1; // placeholder sequence
    record.id = id;
    result = record.doc.assign(std::move(candidate), _owner->_config.memory.allocation);
    if (!result) return result;
    result = FreshBuildJournalRecord(*_owner, record, _owner->_config.maxJournalRecordBytes);
    if (!result) return result;

    JsonDocument resultDoc(&FreshJsonAllocator());
    if (returnMode == FreshReturn::ChangedDocs) {
        JsonArray array = resultDoc.to<JsonArray>();
        if (array.isNull() || resultDoc.overflowed()) {
            return FreshJsonAllocationFailure("update result");
        }
        result = FreshJsonAdd(
            array, record.doc.as<JsonVariantConst>(), resultDoc, "changed documents result"
        );
        if (!result) return result;
        resultDoc.shrinkToFit();
    }

    FreshEvent event;
    {
        FreshLock lock(*_owner->_mutex);
        if (!lock) return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
        FreshResult valid = validateLocked(
            true, FreshModelType::General, "update is only valid for general models"
        );
        if (!valid) return valid;
        if (_state->revision != capturedRevision) {
            return FreshResult::failure(FreshStatus::Busy, "model changed while update was committing");
        }
        const auto found = _state->docs.find(id);
        if (found == _state->docs.end()) {
            return FreshResult::failure(FreshStatus::Busy, "document changed while update was committing");
        }
        const uint64_t commitSequence = _owner->_nextPendingSequence;
        FreshResult sequenceCheck = FreshCheckJournalSequenceRange(commitSequence, 1);
        if (!sequenceCheck) return sequenceCheck;
        sequenceCheck = FreshCheckPreparedJournalSize(
            record, commitSequence, _owner->_config.maxJournalRecordBytes
        );
        if (!sequenceCheck) return sequenceCheck;
        uint64_t nextRevision = 0;
        result = FreshNextRevision(_state->revision, nextRevision, "model revision");
        if (!result) return result;

        record.sequence = _owner->_nextPendingSequence++;
        _state->lastSequence = record.sequence;
        found->second = record.doc;
        _state->pending.push_back(std::move(record));
        _state->dirty = true;
        _state->revision = nextRevision;
        result = FreshResult::success("documents updated", 1);
        if (returnMode == FreshReturn::ChangedDocs) {
            result.doc = std::move(resultDoc);
        }
        event = {
            .type = FreshEventType::DocumentUpdated,
            .modelName = _state->name,
            .documentId = id,
            .affectedCount = 1,
            .result = FreshResult::success("document updated", 1)
        };
    }
    _owner->emitEvent(event);
    return result;
}

FreshResult FreshModel::updateOne(
    FreshPredicate predicate,
    const JsonDocument &patch,
    FreshReturn returnMode
) {
	if (!predicate) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "predicate is required");
	}
	return update(
	    [predicate, updated = false](const JsonDocument &doc) mutable {
		    if (updated || !predicate(doc)) return false;
		    updated = true;
		    return true;
	    },
	    patch,
	    returnMode
	);
}

FreshResult FreshModel::update(
    FreshPredicate predicate,
    const JsonDocument &patch,
    FreshReturn returnMode
) {
	if (_owner == nullptr || _state == nullptr) {
		return FreshResult::failure(FreshStatus::InvalidModel, "invalid model");
	}
	if (!predicate) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "predicate is required");
	}
	const FreshResult validPatch = FreshValidateJsonDocument(patch, "update patch");
	if (!validPatch) return validPatch;
	if (!patch.is<JsonObjectConst>()) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "patch must be an object");
	}

	const uint64_t updateTime = _owner->now();
	uint64_t capturedRevision = 0;
	FreshResultValidator validator;
	std::vector<FreshDocumentSnapshot> snapshot;
	{
		FreshLock lock(*_owner->_mutex);
		if (!lock) return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
		FreshResult valid = validateLocked(
		    true,
		    FreshModelType::General,
		    "update is only valid for general models"
		);
		if (!valid) return valid;
		capturedRevision = _state->revision;
		validator = _state->validator;
		snapshot.reserve(_state->docs.size());
		for (const auto &entry : _state->docs) {
			snapshot.push_back({entry.first, entry.second});
		}
	}

	struct FreshUpdateCandidate {
		std::string id;
		FreshPendingRecord record;
	};
	std::vector<FreshUpdateCandidate> candidates;
	JsonDocument ownedPatch(&FreshJsonAllocator());
	for (const FreshDocumentSnapshot &entry : snapshot) {
		if (!predicate(*entry.doc)) continue;

		// Copy once for the whole batch and only when a record matches.
		if (!ownedPatch.is<JsonObjectConst>()) {
			FreshResult copied = FreshCloneJson(ownedPatch, patch.as<JsonVariantConst>(), "update patch");
			if (!copied) return copied;
		}

		FreshUpdateCandidate candidate;
		candidate.id = entry.id;
		JsonDocument replacement(&FreshJsonAllocator());
		FreshResult result = FreshCloneJson(
		    replacement,
		    entry.doc.as<JsonVariantConst>(),
		    "existing document"
		);
		if (!result) return result;
		result = FreshMergePatch(replacement, ownedPatch);
		if (!result) return result;
		result = FreshJsonSet(replacement["updatedAt"], updateTime, replacement, "updatedAt");
		if (!result) return result;
		result = _owner->checkPayloadSize(
		    measureMsgPack(replacement),
		    _owner->_config.maxDocumentBytes,
		    "document"
		);
		if (!result) return result;
		if (validator) {
			FreshValidationResult validation = validator(replacement);
			if (!validation) {
				return FreshResult::failure(
				    FreshStatus::ValidationFailed,
				    validation.message.c_str()
				);
			}
		}
		candidate.record.op = FreshJournalOp::Update;
		candidate.record.sequence = 1; // placeholder sequence
		candidate.record.id = entry.id;
		result = candidate.record.doc.assign(std::move(replacement), _owner->_config.memory.allocation);
		if (!result) return result;
		result = FreshBuildJournalRecord(
		    *_owner,
		    candidate.record,
		    _owner->_config.maxJournalRecordBytes
		);
		if (!result) return result;
		candidates.push_back(std::move(candidate));
	}
	ownedPatch.clear();

	JsonDocument resultDoc(&FreshJsonAllocator());
	if (!candidates.empty() && returnMode != FreshReturn::None) {
		JsonArray array = resultDoc.to<JsonArray>();
		if (array.isNull() || resultDoc.overflowed()) {
			return FreshJsonAllocationFailure("update result");
		}
		if (returnMode == FreshReturn::ChangedDocs) {
			for (const FreshUpdateCandidate &candidate : candidates) {
				FreshResult addResult = FreshJsonAdd(
				    array,
				    candidate.record.doc.as<JsonVariantConst>(),
				    resultDoc,
				    "changed documents result"
				);
				if (!addResult) return addResult;
			}
		} else {
			for (const FreshDocumentSnapshot &entry : snapshot) {
				const JsonDocument *selected = &*entry.doc;
				for (const FreshUpdateCandidate &candidate : candidates) {
					if (candidate.id == entry.id) {
						selected = &*candidate.record.doc;
						break;
					}
				}
				FreshResult addResult = FreshJsonAdd(
				    array,
				    selected->as<JsonVariantConst>(),
				    resultDoc,
				    "all documents result"
				);
				if (!addResult) return addResult;
			}
		}
		resultDoc.shrinkToFit();
	}

	std::vector<FreshEvent> events;
	FreshResult result = FreshResult::success(
	    candidates.empty() ? "no documents updated" : "documents updated",
	    candidates.size()
	);
	{
		FreshLock lock(*_owner->_mutex);
		if (!lock) return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
		FreshResult valid = validateLocked(
		    true,
		    FreshModelType::General,
		    "update is only valid for general models"
		);
		if (!valid) return valid;
		if (_state->revision != capturedRevision) {
			return FreshResult::failure(FreshStatus::Busy, "model changed while predicate was running");
		}
		const uint64_t commitSequence = _owner->_nextPendingSequence;
		FreshResult sequenceCheck = FreshCheckJournalSequenceRange(commitSequence, candidates.size());
		if (!sequenceCheck) return sequenceCheck;
		for (size_t i = 0; i < candidates.size(); ++i) {
			sequenceCheck = FreshCheckPreparedJournalSize(
				candidates[i].record, commitSequence + i, _owner->_config.maxJournalRecordBytes
			);
			if (!sequenceCheck) return sequenceCheck;
		}
		// A batch must not advance the sequence or mutate any record unless
		// every selected target is still present.
		for (const FreshUpdateCandidate &candidate : candidates) {
			if (_state->docs.find(candidate.id) == _state->docs.end()) {
				return FreshResult::failure(FreshStatus::Busy, "model changed while update was committing");
			}
		}
		uint64_t nextRevision = _state->revision;
		if (!candidates.empty()) {
			FreshResult revisionResult = FreshNextRevision(_state->revision, nextRevision, "model revision");
			if (!revisionResult) return revisionResult;
		}

		_owner->_nextPendingSequence += candidates.size();
		size_t journalIndex = 0;
		for (FreshUpdateCandidate &candidate : candidates) {
			candidate.record.sequence = commitSequence + journalIndex++;
			// Every target was checked above, under the same database lock.
			auto found = _state->docs.find(candidate.id);
			_state->lastSequence = candidate.record.sequence;
			found->second = candidate.record.doc;
			_state->pending.push_back(std::move(candidate.record));
			_state->dirty = true;
			events.push_back({
			    .type = FreshEventType::DocumentUpdated,
			    .modelName = _state->name,
			    .documentId = candidate.id,
			    .affectedCount = 1,
			    .result = FreshResult::success("document updated", 1)
			});
		}
		_state->revision = nextRevision;
		if (!candidates.empty() && returnMode != FreshReturn::None) {
			result.doc = std::move(resultDoc);
		}
	}
	for (const FreshEvent &event : events) _owner->emitEvent(event);
	return result;
}

FreshResult FreshModel::deleteById(const char *id) {
	if (id == nullptr) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "id is required");
	}
	return deleteById(std::string(id));
}

FreshResult FreshModel::deleteById(const std::string &id) {
    if (_owner == nullptr || _state == nullptr) {
        return FreshResult::failure(FreshStatus::InvalidModel, "invalid model");
    }
    if (id.empty()) {
        return FreshResult::failure(FreshStatus::InvalidArgument, "id is required");
    }

    FreshEvent event;
    {
        FreshLock lock(*_owner->_mutex);
        if (!lock) return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
        FreshResult valid = validateLocked(
            true, FreshModelType::General, "delete is only valid for general models"
        );
        if (!valid) return valid;
        const auto found = _state->docs.find(id);
        if (found == _state->docs.end()) {
            return FreshResult::success("no documents deleted", 0);
        }
        FreshResult sequenceCheck = FreshCheckJournalSequenceRange(_owner->_nextPendingSequence, 1);
        if (!sequenceCheck) return sequenceCheck;
        uint64_t nextRevision = 0;
        FreshResult revisionResult = FreshNextRevision(_state->revision, nextRevision, "model revision");
        if (!revisionResult) return revisionResult;

        FreshPendingRecord record;
        record.op = FreshJournalOp::Delete;
        record.sequence = 1; // placeholder sequence
        record.id = id;
        FreshResult journal = FreshBuildJournalRecord(
            *_owner, record, _owner->_config.maxJournalRecordBytes
        );
        if (!journal) return journal;
        journal = FreshCheckPreparedJournalSize(
            record, _owner->_nextPendingSequence, _owner->_config.maxJournalRecordBytes
        );
        if (!journal) return journal;
        record.sequence = _owner->_nextPendingSequence;

        // All fallible preparation precedes changes to the model and journal.
        _state->pending.push_back(std::move(record));
        _owner->_nextPendingSequence++;
        _state->lastSequence = _owner->_nextPendingSequence - 1;
        _state->docs.erase(found);
        _state->dirty = true;
        _state->revision = nextRevision;
        event = {
            .type = FreshEventType::DocumentDeleted,
            .modelName = _state->name,
            .documentId = id,
            .affectedCount = 1,
            .result = FreshResult::success("document deleted", 1)
        };
    }
    _owner->emitEvent(event);
    return FreshResult::success("documents deleted", 1);
}

FreshResult FreshModel::deleteOne(FreshPredicate predicate) {
	if (!predicate) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "predicate is required");
	}
	return deleteMany(
	    [predicate, deleted = false](const JsonDocument &doc) mutable {
		    if (deleted || !predicate(doc)) return false;
		    deleted = true;
		    return true;
	    }
	);
}

FreshResult FreshModel::deleteMany(FreshPredicate predicate) {
	if (_owner == nullptr || _state == nullptr) {
		return FreshResult::failure(FreshStatus::InvalidModel, "invalid model");
	}
	if (!predicate) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "predicate is required");
	}

	uint64_t capturedRevision = 0;
	std::vector<FreshDocumentSnapshot> snapshot;
	{
		FreshLock lock(*_owner->_mutex);
		if (!lock) return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
		FreshResult valid = validateLocked(
		    true,
		    FreshModelType::General,
		    "delete is only valid for general models"
		);
		if (!valid) return valid;
		capturedRevision = _state->revision;
		snapshot.reserve(_state->docs.size());
		for (const auto &entry : _state->docs) {
			snapshot.push_back({entry.first, entry.second});
		}
	}

	std::vector<FreshPendingRecord> records;
	for (const FreshDocumentSnapshot &entry : snapshot) {
		if (!predicate(*entry.doc)) continue;
		FreshPendingRecord record;
		record.op = FreshJournalOp::Delete;
		record.sequence = 1; // placeholder sequence
		record.id = entry.id;
		FreshResult recordResult = FreshBuildJournalRecord(
		    *_owner,
		    record,
		    _owner->_config.maxJournalRecordBytes
		);
		if (!recordResult) return recordResult;
		records.push_back(std::move(record));
	}

	std::vector<FreshEvent> events;
	FreshResult result = FreshResult::success(
	    records.empty() ? "no documents deleted" : "documents deleted",
	    records.size()
	);
	{
		FreshLock lock(*_owner->_mutex);
		if (!lock) return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
		FreshResult valid = validateLocked(
		    true,
		    FreshModelType::General,
		    "delete is only valid for general models"
		);
		if (!valid) return valid;
		if (_state->revision != capturedRevision) {
			return FreshResult::failure(FreshStatus::Busy, "model changed while predicate was running");
		}
		const uint64_t commitSequence = _owner->_nextPendingSequence;
		FreshResult sequenceCheck = FreshCheckJournalSequenceRange(commitSequence, records.size());
		if (!sequenceCheck) return sequenceCheck;
		for (size_t i = 0; i < records.size(); ++i) {
			sequenceCheck = FreshCheckPreparedJournalSize(
				records[i], commitSequence + i, _owner->_config.maxJournalRecordBytes
			);
			if (!sequenceCheck) return sequenceCheck;
		}
		// Check the entire batch before deleting the first record.
		for (const FreshPendingRecord &record : records) {
			if (_state->docs.find(record.id) == _state->docs.end()) {
				return FreshResult::failure(FreshStatus::Busy, "model changed while delete was committing");
			}
		}
		uint64_t nextRevision = _state->revision;
		if (!records.empty()) {
			FreshResult revisionResult = FreshNextRevision(_state->revision, nextRevision, "model revision");
			if (!revisionResult) return revisionResult;
		}

		_owner->_nextPendingSequence += records.size();
		size_t journalIndex = 0;
		for (FreshPendingRecord &record : records) {
			record.sequence = commitSequence + journalIndex++;
			// Every target was checked above, under the same database lock.
			_state->docs.erase(record.id);
			_state->lastSequence = record.sequence;
			const std::string id = record.id;
			_state->pending.push_back(std::move(record));
			_state->dirty = true;
			events.push_back({
			    .type = FreshEventType::DocumentDeleted,
			    .modelName = _state->name,
			    .documentId = id,
			    .affectedCount = 1,
			    .result = FreshResult::success("document deleted", 1)
			});
		}
		_state->revision = nextRevision;
	}
	for (const FreshEvent &event : events) _owner->emitEvent(event);
	return result;
}

FreshResult FreshModel::retrieve() const {
	return retrieve(nullptr, FreshStreamRetrieveOptions());
}

FreshResult FreshModel::retrieve(const FreshStreamRetrieveOptions &options) const {
	return retrieve(nullptr, options);
}

FreshResult FreshModel::retrieve(
    FreshPredicate predicate,
    const FreshStreamRetrieveOptions &options
) const {
	if (_owner == nullptr || _state == nullptr) {
		return FreshResult::failure(FreshStatus::InvalidModel, "invalid model");
	}

	std::vector<FreshDocument> snapshot;
	{
		FreshLock lock(*_owner->_mutex);
		if (!lock) return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
		FreshResult valid = validateLocked(
		    true,
		    FreshModelType::Stream,
		    "retrieve is only valid for stream models"
		);
		if (!valid) return valid;
		snapshot.reserve(_state->streamEntries.size());
		snapshot.assign(_state->streamEntries.begin(), _state->streamEntries.end());
	}

	JsonDocument resultDoc(&FreshJsonAllocator());
	JsonArray array = resultDoc.to<JsonArray>();
	if (array.isNull() || resultDoc.overflowed()) {
		return FreshJsonAllocationFailure("stream result");
	}
	size_t skipped = 0;
	size_t affectedCount = 0;
	const size_t total = snapshot.size();
	for (size_t i = 0; i < total; ++i) {
		const size_t index = options.reverse ? total - 1 - i : i;
		const JsonDocument &entry = *snapshot[index];
		if (predicate && !predicate(entry)) continue;
		if (skipped < options.offset) {
			skipped++;
			continue;
		}
		FreshResult addResult = FreshJsonAdd(
		    array,
		    entry.as<JsonVariantConst>(),
		    resultDoc,
		    "stream result"
		);
		if (!addResult) return addResult;
		affectedCount++;
		if (options.limit > 0 && affectedCount >= options.limit) break;
	}
	resultDoc.shrinkToFit();
	FreshResult result = FreshResult::success(
	    affectedCount == 0 ? "no stream entries found" : "stream entries found",
	    affectedCount
	);
	result.doc = std::move(resultDoc);
	return result;
}

FreshResult FreshModel::streamTo(Print &out) const {
	if (_owner == nullptr || _state == nullptr) {
		return FreshResult::failure(FreshStatus::InvalidModel, "invalid model");
	}
	std::vector<FreshDocument> snapshot;
	{
		FreshLock lock(*_owner->_mutex);
		if (!lock) return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
		FreshResult valid = validateLocked(
		    true,
		    FreshModelType::Stream,
		    "streamTo is only valid for stream models"
		);
		if (!valid) return valid;
		snapshot.reserve(_state->streamEntries.size());
		snapshot.assign(_state->streamEntries.begin(), _state->streamEntries.end());
	}

	size_t bytes = 0;
	for (const FreshDocument &entry : snapshot) {
		const size_t expected = measureMsgPack(*entry);
		const size_t written = serializeMsgPack(*entry, out);
		if (written != expected) {
			return FreshResult::failure(FreshStatus::FileSystemError, "stream export was truncated", bytes);
		}
		bytes += written;
	}
	return FreshResult::success("stream exported", bytes);
}

FreshModelResult Fresh::createModel(const char *modelName) {
	FreshModelType type = FreshModelType::General;
	{
		FreshLock lock(*_mutex);
		if (!lock) {
			return {.result = false, .status = FreshStatus::InternalError, .message = "failed to lock database"};
		}
		if (!_initialized) {
			return {.result = false, .status = FreshStatus::NotInitialized, .message = "database not initialized"};
		}
		type = _config.defaultModelType;
	}
	return createModel(modelName, type);
}

bool Fresh::hasQuarantinedModelsLocked() const {
	for (const auto &entry : _models) {
		if (entry.second->quarantined) return true;
	}
	return false;
}

FreshModel Fresh::model(const char *modelName) {
	if (!FreshIsValidName(modelName)) return FreshModel();
	FreshLock lock(*_mutex);
	if (!lock || !_initialized || _stopping || _lifecycle != Lifecycle::Running) return FreshModel();
	auto found = _models.find(modelName);
	if (found == _models.end() || found->second->dropped || found->second->quarantined) {
		return FreshModel();
	}
	return FreshModel(this, found->second);
}

FreshModelResult Fresh::createModel(const char *modelName, FreshModelType type) {
	if (!FreshIsValidName(modelName)) {
		return {.result = false, .status = FreshStatus::InvalidArgument, .message = "invalid model name"};
	}

	FreshEvent event;
	std::shared_ptr<FreshModel::State> state;
	{
		FreshLock lock(*_mutex);
		if (!lock) {
			return {.result = false, .status = FreshStatus::InternalError, .message = "failed to lock database"};
		}
		if (!_initialized) {
			return {.result = false, .status = FreshStatus::NotInitialized, .message = "database not initialized"};
		}
		if (_stopping || _lifecycle != Lifecycle::Running) {
			return {.result = false, .status = FreshStatus::Busy, .message = "database is stopping"};
		}
		if (!_storage || !_storage->isMounted()) {
			return {
			    .result = false,
			    .status = FreshStatus::StorageUnavailable,
			    .message = "storage is unavailable"
			};
		}
		FreshStorageScope storageScope(_storage.get());
		auto existing = _models.find(modelName);
		if (existing != _models.end()) {
			if (existing->second->quarantined) {
				return {.result = false, .status = FreshStatus::CorruptData, .message = "model is quarantined"};
			}
			if (existing->second->dropped) {
				return {.result = false, .status = FreshStatus::InvalidModel, .message = "model was dropped"};
			}
			if (existing->second->type != type) {
				return {.result = false, .status = FreshStatus::ModelExists, .message = "model already exists with different type"};
			}
			return {
			    .result = true,
			    .status = FreshStatus::Ok,
			    .message = "model opened",
			    .model = FreshModel(this, existing->second),
			    .affectedCount = 1
			};
		}
		uint64_t nextDatabaseRevision = 0;
		FreshResult revisionResult = FreshNextRevision(_databaseRevision, nextDatabaseRevision, "database revision");
		if (!revisionResult) {
			return {.result = false, .status = revisionResult.status, .message = revisionResult.message};
		}

		std::set<std::string> reservedStorageIds;
		for (const auto &entry : _models) {
			if (!entry.second->storageId.empty()) {
				reservedStorageIds.insert(entry.second->storageId);
			}
		}
		std::string storageId;
		FreshResult storageIdResult = allocateUniqueStorageId(reservedStorageIds, storageId);
		if (!storageIdResult) {
			return {
			    .result = false,
			    .status = storageIdResult.status,
			    .message = storageIdResult.message
			};
		}

		state = std::make_shared<FreshModel::State>(_config.memory.allocation);
		if (!state) {
			return {.result = false, .status = FreshStatus::OutOfMemory, .message = "failed to allocate model state"};
		}
		state->name = modelName;
		state->storageId = storageId;
		state->type = type;
		state->dirty = true;
		_models[state->name] = state;
		_manifestDirty = true;
		_manifestEpoch++;
		_databaseRevision = nextDatabaseRevision;
		event = {
		    .type = FreshEventType::ModelCreated,
		    .modelName = state->name,
		    .result = FreshResult::success("model created")
		};
	}
	emitEvent(event);
	return {
	    .result = true,
	    .status = FreshStatus::Ok,
	    .message = "model created",
	    .model = FreshModel(this, state),
	    .affectedCount = 1
	};
}

FreshResult Fresh::dropModel(const char *modelName) {
	return stageDrop(modelName, false);
}

FreshResult Fresh::discardQuarantinedModel(const char *modelName) {
	return stageDrop(modelName, true);
}

FreshResult Fresh::stageDrop(const char *modelName, bool quarantineOnly) {
	if (!FreshIsValidName(modelName)) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "invalid model name");
	}

	FreshEvent event;
	FreshResult result;
	{
		FreshLock lock(*_mutex);
		if (!lock) return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
		if (!_initialized) return FreshResult::failure(FreshStatus::NotInitialized, "database not initialized");
		if (_stopping || _lifecycle != Lifecycle::Running) {
			return FreshResult::failure(FreshStatus::Busy, "database is stopping");
		}
		auto found = _models.find(modelName);
		if (found == _models.end()) return FreshResult::failure(FreshStatus::ModelNotFound, "model not found");
		if (quarantineOnly && !found->second->quarantined) {
			return FreshResult::failure(FreshStatus::InvalidArgument, "model is not quarantined");
		}
		if (!quarantineOnly && found->second->quarantined) {
			return FreshResult::failure(FreshStatus::CorruptData, "model is quarantined");
		}
		if (found->second->dropped) return FreshResult::failure(FreshStatus::InvalidModel, "model was dropped");

		uint64_t nextStateRevision = 0;
		uint64_t nextDatabaseRevision = 0;
		result = FreshNextRevision(found->second->revision, nextStateRevision, "model revision");
		if (!result) return result;
		result = FreshNextRevision(_databaseRevision, nextDatabaseRevision, "database revision");
		if (!result) return result;
		found->second->dropped = true;
		found->second->dirty = true;
		found->second->snapshotRequired = false;
		found->second->pending.clear();
		found->second->storageEpoch++;
		found->second->revision = nextStateRevision;
		_manifestDirty = true;
		_manifestEpoch++;
		_databaseRevision = nextDatabaseRevision;
		result = FreshResult::success("model dropped", 1);
		event = {
		    .type = FreshEventType::ModelDropped,
		    .modelName = modelName,
		    .affectedCount = 1,
		    .result = result
		};
	}
	emitEvent(event);
	return result;
}

FreshResult Fresh::dropModels(std::initializer_list<const char *> modelNames) {
	// Reject a mixed request before deleting any healthy models.
	{
		FreshLock lock(*_mutex);
		if (!lock) return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
		for (const char *name : modelNames) {
			if (!name) continue;
			auto found = _models.find(name);
			if (found != _models.end() && found->second->quarantined) {
				return FreshResult::failure(FreshStatus::CorruptData, "model is quarantined");
			}
		}
	}
	size_t affected = 0;
	for (const char *name : modelNames) {
		FreshResult result = dropModel(name);
		if (!result) return FreshResult::failure(result.status, result.message.c_str(), affected);
		affected++;
	}
	return FreshResult::success("models dropped", affected);
}

FreshResult Fresh::dropAllModels() {
	std::vector<std::string> names;
	{
		FreshLock lock(*_mutex);
		if (!lock) return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
		if (!_initialized) return FreshResult::failure(FreshStatus::NotInitialized, "database not initialized");
		if (_stopping || _lifecycle != Lifecycle::Running) {
			return FreshResult::failure(FreshStatus::Busy, "database is stopping");
		}
		if (hasQuarantinedModelsLocked()) {
			return FreshResult::failure(FreshStatus::CorruptData, "cannot drop quarantined models");
		}
		for (const auto &entry : _models) {
			if (!entry.second->dropped) names.push_back(entry.first);
		}
	}
	size_t affected = 0;
	for (const std::string &name : names) {
		FreshResult result = dropModel(name.c_str());
		if (!result) return FreshResult::failure(result.status, result.message.c_str(), affected);
		affected++;
	}
	return FreshResult::success("all models dropped", affected);
}

FreshResult Fresh::renameModel(const char *oldName, const char *newName) {
	if (!FreshIsValidName(oldName) || !FreshIsValidName(newName)) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "invalid model name");
	}

	FreshEvent event;
	FreshResult result;
	{
		FreshLock lock(*_mutex);
		if (!lock) return FreshResult::failure(FreshStatus::InternalError, "failed to lock database");
		if (!_initialized) return FreshResult::failure(FreshStatus::NotInitialized, "database not initialized");
		if (_stopping || _lifecycle != Lifecycle::Running) {
			return FreshResult::failure(FreshStatus::Busy, "database is stopping");
		}
		auto found = _models.find(oldName);
		if (found == _models.end()) return FreshResult::failure(FreshStatus::ModelNotFound, "model not found");
		if (found->second->quarantined) {
			return FreshResult::failure(FreshStatus::CorruptData, "model is quarantined");
		}
		if (found->second->dropped) return FreshResult::failure(FreshStatus::InvalidModel, "model was dropped");
		if (strcmp(oldName, newName) == 0) return FreshResult::success("model name unchanged");
		if (_models.find(newName) != _models.end()) {
			return FreshResult::failure(FreshStatus::ModelExists, "target model already exists");
		}
		uint64_t nextStateRevision = 0;
		uint64_t nextDatabaseRevision = 0;
		result = FreshNextRevision(found->second->revision, nextStateRevision, "model revision");
		if (!result) return result;
		result = FreshNextRevision(_databaseRevision, nextDatabaseRevision, "database revision");
		if (!result) return result;

		auto state = found->second;
		_models.erase(found);
		state->name = newName;
		state->revision = nextStateRevision;
		_models[state->name] = state;
		_manifestDirty = true;
		_manifestEpoch++;
		_databaseRevision = nextDatabaseRevision;
		result = FreshResult::success("model renamed", 1);
		event = {
		    .type = FreshEventType::ModelRenamed,
		    .modelName = newName,
		    .previousModelName = oldName,
		    .affectedCount = 1,
		    .result = result
		};
	}
	emitEvent(event);
	return result;
}
