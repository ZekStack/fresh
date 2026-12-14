#pragma once

#include "FreshInternal.h"

// The directory is already inside the database's protected storage scope.
// New segment files are immutable after publication. Only descriptors rotate.
namespace FreshSegments {
constexpr uint32_t Magic = 0x35435246; // FRC5

inline uint32_t get32(const uint8_t *p) {
	uint32_t value = 0;
	for (unsigned i = 0; i < 4; ++i)
		value |= static_cast<uint32_t>(p[i]) << (8 * i);
	return value;
}

constexpr size_t FrameBytes = 16;
constexpr size_t TargetBytes = 16 * 1024;
constexpr size_t MaxRecords = 128;

struct Range {
	size_t begin = 0;
	size_t count = 0;
	size_t bytes = 0;
};

struct Plan {
	std::vector<Range> ranges;
	size_t dataBytes = 0;
};

FreshResult plan(const std::vector<FreshDocument> &documents, size_t limit, Plan &result);
FreshResult stage(
    const std::string &path,
    uint64_t generation,
    const JsonDocument &previous,
    const std::vector<FreshDocument> &documents,
    const Plan &plan,
    JsonDocument &descriptor
);
FreshResult read(
    const std::string &path,
    const JsonDocument &descriptor,
    size_t limit,
    Strata::Placement placement,
    const std::function<FreshResult(JsonDocument &&)> &consume
);
FreshResult collect(const std::string &path, const JsonDocument &descriptor);
FreshResult restore(
    const std::string &path,
    const std::string &id,
    FreshModelType type,
    const std::vector<FreshDocument> &documents,
    size_t limit
);
} // namespace FreshSegments
