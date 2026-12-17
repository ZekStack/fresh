#pragma once

// Private wire format for FreshStorage.cpp. All integers are little-endian.
// Never persist the layout or padding of a C++ object.
namespace FreshJournal {

constexpr size_t PageSize = 20;
constexpr size_t CommitSize = 12;
static_assert(FreshJournalHeaderSize == 16);

inline void put32(uint8_t *out, uint32_t value) {
	for (unsigned i = 0; i < 4; ++i) out[i] = static_cast<uint8_t>(value >> (8 * i));
}

inline uint32_t get32(const uint8_t *in) {
	uint32_t value = 0;
	for (unsigned i = 0; i < 4; ++i) value |= static_cast<uint32_t>(in[i]) << (8 * i);
	return value;
}

inline uint32_t pageHeader(uint8_t *out, const std::string &storageId, uint64_t offset, uint8_t count) {
	put32(out, FreshJournalMagic);
	out[4] = static_cast<uint8_t>(FreshJournalVersion);
	out[5] = static_cast<uint8_t>(FreshJournalVersion >> 8);
	out[6] = 0;
	out[7] = count;
	put32(out + 8, static_cast<uint32_t>(offset));
	put32(out + 12, static_cast<uint32_t>(offset >> 32));
	const uint32_t seed = FreshCRC32(reinterpret_cast<const uint8_t *>(storageId.data()), storageId.size());
	const uint32_t crc = FreshCRC32(out, 16, seed);
	put32(out + 16, crc);
	return crc;
}

// Each header protects the length before recovery trusts it. Chaining
// the previous CRC also binds the final marker to the ordered payload CRCs.
inline uint32_t recordHeader(
    uint8_t *out, uint8_t index, FreshJournalOp op, uint32_t size, uint32_t payloadCRC, uint32_t previous
) {
	out[0] = 'F';
	out[1] = 'R';
	out[2] = index;
	out[3] = static_cast<uint8_t>(op);
	put32(out + 4, size);
	put32(out + 8, payloadCRC);
	const uint32_t crc = FreshCRC32(out, 12, previous);
	put32(out + 12, crc);
	return crc;
}

inline void commitMarker(uint8_t *out, uint32_t pageCRC) {
	put32(out, 0x544d4346); // FCMT
	put32(out + 4, pageCRC);
	put32(out + 8, FreshCRC32(out, 8));
}

// A deletion in the middle can leave fewer bytes than the declared payload.
// A surviving commit marker in those bytes makes a torn tail ambiguous.
inline bool containsCommit(const FreshBuffer &bytes) {
	for (size_t i = 0; i + CommitSize <= bytes.size(); ++i) {
		const uint8_t *p = bytes.data() + i;
		if (p[0] == 'F' && get32(p) == 0x544d4346 && get32(p + 8) == FreshCRC32(p, 8)) return true;
	}
	return false;
}

// A backend short read inside the reported file size is an I/O failure.
// Only physical EOF can end an incomplete frame.
struct Reader {
	FreshFile &file;
	size_t remaining;
	size_t taken = 0;
	int received = 0;

	bool read(uint8_t *out, size_t length) {
		taken = std::min(length, remaining);
		remaining -= taken;
		received = taken == 0 ? 0 : file.read(out, taken);
		return received == static_cast<int>(taken) && file.error() == 0;
	}
};

inline FreshResult decode(
    const FreshBuffer &payload, FreshPendingRecord &record, uint64_t previous, Strata::Placement placement
) {
	JsonDocument row(&FreshJsonAllocator(placement));
	const auto error = deserializeMsgPack(row, payload.data(), payload.size());
	if (error == DeserializationError::NoMemory || row.overflowed()) {
		return FreshResult::failure(FreshStatus::OutOfMemory, "failed to decode journal record");
	}
	if (error || !row["sequence"].is<uint64_t>() || !row["id"].is<const char *>() ||
	    row["doc"].isUnbound() || strcmp(row["op"] | "", FreshJournalOpToString(record.op)) != 0) {
		return FreshResult::failure(FreshStatus::CorruptData, "invalid journal record");
	}
	record.sequence = row["sequence"].as<uint64_t>();
	record.id = row["id"].as<const char *>();
	const bool append = record.op == FreshJournalOp::Append;
	if (record.sequence <= previous || record.sequence == UINT64_MAX || append != record.id.empty() ||
	    (!row["maxEntries"].isUnbound() && (!append || !row["maxEntries"].is<size_t>()))) {
		return FreshResult::failure(FreshStatus::CorruptData, "invalid journal sequence, id or retention");
	}
	record.maxEntries = row["maxEntries"].as<size_t>();
	if (record.op == FreshJournalOp::Delete) {
		if (!row["doc"].isNull()) {
			return FreshResult::failure(FreshStatus::CorruptData, "invalid journal deletion");
		}
		return FreshResult::success();
	}
	if (!append && record.id != (row["doc"]["_id"] | "")) {
		return FreshResult::failure(FreshStatus::CorruptData, "journal document id mismatch");
	}
	JsonDocument document;
	FreshResult cloned = FreshCloneJson(document, row["doc"].as<JsonVariantConst>(), "journal document", placement);
	if (!cloned) return cloned;
	return record.doc.assign(std::move(document), placement);
}

} // namespace FreshJournal
