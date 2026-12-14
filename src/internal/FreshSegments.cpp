#include "FreshSegments.h"
#include "FreshStorageContext.h"

namespace FreshSegments {
namespace {

void put32(uint8_t *p, uint32_t value) {
	for (unsigned i = 0; i < 4; ++i)
		p[i] = static_cast<uint8_t>(value >> (8 * i));
}

FreshResult corrupt(const std::string &message) {
	return FreshResult::failure(FreshStatus::CorruptData, message.c_str());
}

std::string name(uint64_t generation, size_t index) {
	return "seg-" + std::to_string(generation) + "-" + std::to_string(index) + ".bin";
}

FreshResult
encode(const std::vector<FreshDocument> &documents, const Range &range, FreshBuffer &bytes) {
	if (!bytes.allocate(range.bytes, FreshAllocationCategory::DurableSlotPayload)) {
		return FreshResult::failure(FreshStatus::OutOfMemory, "segment buffer");
	}
	size_t offset = 0;
	for (size_t i = 0; i < range.count; ++i) {
		const auto &doc = *documents[range.begin + i];
		const size_t length = measureMsgPack(doc);
		if (range.bytes - offset < FrameBytes || length > range.bytes - offset - FrameBytes) {
			return FreshResult::failure(FreshStatus::InternalError, "segment plan changed");
		}
		auto *frame = bytes.data() + offset;
		if (serializeMsgPack(doc, frame + FrameBytes, length) != length) {
			return FreshResult::failure(FreshStatus::InternalError, "short segment encoding");
		}
		put32(frame, Magic);
		put32(frame + 4, length);
		put32(frame + 8, FreshCRC32(frame + FrameBytes, length));
		put32(frame + 12, FreshCRC32(frame, 12));
		offset += FrameBytes + length;
	}
	if (offset != range.bytes)
		return corrupt("incomplete segment");
	return FreshResult::success();
}

FreshResult compare(const std::string &path, const FreshBuffer &bytes) {
	auto file = FreshCurrentFileSystem().open(path.c_str(), "r");
	if (!file)
		return FreshResult::failure(FreshStatus::FileSystemError, "cannot reopen segment");
	if (file.size() != bytes.size())
		return corrupt("segment length mismatch");
	uint8_t block[256];
	for (size_t offset = 0; offset < bytes.size(); offset += sizeof(block)) {
		const size_t count = std::min(sizeof(block), bytes.size() - offset);
		if (file.read(block, count) != static_cast<int>(count)) {
			return FreshResult::failure(
			    FreshStatus::FileSystemError,
			    "segment verification read failed"
			);
		}
		if (memcmp(block, bytes.data() + offset, count) != 0)
			return corrupt("segment verification mismatch");
	}
	return file.close();
}
} // namespace

FreshResult plan(const std::vector<FreshDocument> &documents, size_t limit, Plan &out) {
	out = {};
	for (size_t i = 0; i < documents.size(); ++i) {
		const size_t length = measureMsgPack(*documents[i]);
		if (!length || length > limit - out.dataBytes) {
			return FreshResult::failure(
			    FreshStatus::SizeLimitExceeded,
			    "snapshot size limit exceeded",
			    out.dataBytes + length
			);
		}
		const size_t size = FrameBytes + length;
		if (out.ranges.empty() || out.ranges.back().count == MaxRecords ||
		    out.ranges.back().bytes + size > TargetBytes) {
			out.ranges.push_back({i, 0, 0});
		}
		out.ranges.back().bytes += size;
		out.ranges.back().count++;
		out.dataBytes += length;
	}
	return FreshResult::success();
}

FreshResult stage(
    const std::string &path,
    uint64_t generation,
    const JsonDocument &previous,
    const std::vector<FreshDocument> &documents,
    const Plan &plan,
    JsonDocument &descriptor
) {
	JsonArray segments;
	auto result =
	    FreshJsonCreateArray(descriptor["segments"], descriptor, segments, "snapshot segments");
	if (!result)
		return result;
	const JsonArrayConst old = previous["segments"].as<JsonArrayConst>();
	for (size_t i = 0; i < plan.ranges.size(); ++i) {
		if (i)
			vTaskDelay(1);
		const auto &range = plan.ranges[i];
		FreshBuffer bytes;
		result = encode(documents, range, bytes);
		if (!result)
			return result;
		const uint32_t crc = FreshCRC32(bytes.data(), bytes.size());
		const auto prior = old[i];
		uint64_t source = generation;
		if (prior["crc"].is<uint32_t>() && prior["crc"].as<uint32_t>() == crc &&
		    prior["count"].as<size_t>() == range.count &&
		    prior["bytes"].as<size_t>() == range.bytes) {
			source = prior["generation"].as<uint64_t>();
			if (!source || source >= generation)
				return corrupt("invalid previous segment generation");
		}
		const auto target = FreshJoinPath(path, name(source, i));
		if (source == generation) {
			// A repeated attempt may replace an unpublished file left by a reset.
			auto file = FreshCurrentFileSystem().open(target.c_str(), "w");
			if (!file || file.write(bytes.data(), bytes.size()) != bytes.size() ||
			    file.getWriteError()) {
				return FreshResult::failure(FreshStatus::FileSystemError, "segment write failed");
			}
			result = file.syncAndClose();
			if (!result)
				return result;
		}
		// Check reused bytes too. CRC equality by itself is insufficient for reuse.
		result = compare(target, bytes);
		if (!result)
			return result;
		JsonObject row;
		result = FreshJsonAddObject(segments, descriptor, row, "segment reference");
		if (!result)
			return result;
		if (!row["generation"].set(source) || !row["count"].set(range.count) ||
		    !row["bytes"].set(range.bytes) || !row["crc"].set(crc) || descriptor.overflowed()) {
			return FreshJsonAllocationFailure("segment reference");
		}
	}
	return FreshResult::success();
}

FreshResult read(
    const std::string &path,
    const JsonDocument &descriptor,
    size_t limit,
    Strata::Placement placement,
    const std::function<FreshResult(JsonDocument &&)> &consume
) {
	if (!descriptor["segments"].is<JsonArrayConst>())
		return corrupt("missing segment index");
	size_t index = 0, count = 0, total = 0;
	for (JsonObjectConst row : descriptor["segments"].as<JsonArrayConst>()) {
		const uint64_t generation = row["generation"] | 0ULL;
		const size_t n = row["count"] | size_t{0};
		const size_t length = row["bytes"] | size_t{0};
		if (!generation || !n || n > MaxRecords || length < n * FrameBytes ||
		    length - n * FrameBytes > limit - total || !row["crc"].is<uint32_t>() ||
		    (length > TargetBytes && n != 1))
			return corrupt("invalid segment reference");
		if (index)
			vTaskDelay(1);
		const std::string fileName = name(generation, index++);
		const std::string target = FreshJoinPath(path, fileName);
		bool exists = false;
		auto result = FreshCurrentFileSystem().exists(target.c_str(), exists);
		if (!result)
			return result;
		if (!exists)
			return corrupt("missing " + fileName);
		auto file = FreshCurrentFileSystem().open(target.c_str(), "r");
		if (!file)
			return FreshResult::failure(FreshStatus::FileSystemError, "cannot open segment");
		if (file.size() != length)
			return corrupt("invalid length in " + fileName);
		FreshBuffer bytes;
		if (!bytes.allocate(length, placement, FreshAllocationCategory::DurableSlotPayload)) {
			return FreshResult::failure(FreshStatus::OutOfMemory, "segment read buffer");
		}
		if (file.read(bytes.data(), length) != static_cast<int>(length) || file.error()) {
			return FreshResult::failure(FreshStatus::FileSystemError, "segment read failed");
		}
		const uint8_t *data = bytes.data();
		size_t offset = 0;
		for (size_t i = 0; i < n; ++i) {
			const auto *frame = data + offset;
			if (length - offset < FrameBytes || get32(frame) != Magic ||
			    FreshCRC32(frame, 12) != get32(frame + 12))
				return corrupt("bad frame header in " + fileName);
			const size_t size = get32(frame + 4);
			if (!size || size > length - offset - FrameBytes ||
			    FreshCRC32(frame + FrameBytes, size) != get32(frame + 8)) {
				return corrupt("bad record " + std::to_string(i) + " in " + fileName);
			}
			JsonDocument doc(&FreshJsonAllocator(placement));
			const auto error = deserializeMsgPack(doc, frame + FrameBytes, size);
			if (error == DeserializationError::NoMemory || doc.overflowed()) {
				return FreshResult::failure(FreshStatus::OutOfMemory, "snapshot record");
			}
			if (error || !doc.is<JsonObjectConst>())
				return corrupt("invalid record in " + fileName);
			result = consume(std::move(doc));
			if (!result)
				return result;
			count++;
			total += size;
			offset += FrameBytes + size;
		}
		if (offset != length || FreshCRC32(data, length) != row["crc"].as<uint32_t>()) {
			return corrupt("segment checksum mismatch: " + fileName);
		}
	}
	if (count != descriptor["recordCount"].as<uint64_t>())
		return corrupt("snapshot record count mismatch");
	return FreshResult::success();
}

FreshResult collect(const std::string &path, const JsonDocument &descriptor) {
	std::set<std::string> keep;
	size_t index = 0;
	for (JsonObjectConst row : descriptor["segments"].as<JsonArrayConst>()) {
		keep.insert(name(row["generation"].as<uint64_t>(), index++));
	}
	std::vector<FreshDirectoryEntry> files;
	auto result = FreshCurrentStorage()->listDirectory(path.c_str(), files);
	if (!result)
		return result;
	for (const auto &file : files) {
		const auto &s = file.name;
		if (file.isDirectory || s.size() < 11 || s.compare(0, 4, "seg-") != 0 ||
		    s.compare(s.size() - 4, 4, ".bin") != 0 || keep.count(s))
			continue;
		const auto dash = s.find_first_not_of("0123456789", 4);
		if (dash == 4 || dash >= s.size() - 5 || s[dash] != '-' ||
		    s.find_first_not_of("0123456789", dash + 1) != s.size() - 4)
			continue;
		result = FreshCurrentStorage()->removeFile(FreshJoinPath(path, s).c_str());
		if (!result)
			return result;
	}
	return FreshResult::success();
}
} // namespace FreshSegments
