#include "Fresh.h"
#include "internal/FreshSegments.h"

#include <cerrno>
#include <cstdio>
#include <dirent.h>
#include <sys/stat.h>

namespace {

// Treat the filenames on damaged media, including filenames supplied back by
// the caller, as untrusted. Never derive paths from the manifest or file data.
bool safeComponent(const std::string &name) {
	if (name.empty() || name.back() == '.')
		return false;
	for (unsigned char c : name) {
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
		    c == '_' || c == '-' || c == '.')
			continue;
		return false;
	}
	return true;
}

bool readStatus(const std::string &path, struct stat &status) {
#if defined(ESP32)
	// The supported LittleFS and FatFS volumes have no symbolic links.
	return stat(path.c_str(), &status) == 0;
#else
	return lstat(path.c_str(), &status) == 0;
#endif
}

FreshResult resolveArtifact(
    const std::string &root,
    const std::string &relative,
    bool directory,
    std::string &path,
    struct stat &status
) {
	if (root.empty() || root.front() != '/' || root.find('\0') != std::string::npos ||
	    (!directory && relative.empty())) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "invalid recovery path");
	}
	path = root;
	if (!readStatus(path, status) || !S_ISDIR(status.st_mode)) {
		return FreshResult::failure(
		    FreshStatus::StorageUnavailable,
		    "recovery directory unavailable"
		);
	}
	if (!relative.empty()) {
		size_t start = 0;
		while (true) {
			const size_t end = relative.find('/', start);
			const std::string name = relative.substr(start, end - start);
			if (!safeComponent(name)) {
				return FreshResult::failure(FreshStatus::InvalidArgument, "unsafe recovery path");
			}
			path += "/" + name;
			if (!readStatus(path, status)) {
				return FreshResult::failure(
				    FreshStatus::FileSystemError,
				    "cannot inspect recovery path"
				);
			}
			if (end == std::string::npos)
				break;
			if (!S_ISDIR(status.st_mode)) {
				return FreshResult::failure(
				    FreshStatus::InvalidArgument,
				    "invalid recovery directory"
				);
			}
			start = end + 1;
		}
	}
	if (directory ? !S_ISDIR(status.st_mode) : !S_ISREG(status.st_mode)) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "invalid recovery entry type");
	}
	return FreshResult::success();
}

} // namespace

FreshRecovery::FreshRecovery(std::string mountedDatabasePath)
    : _root(std::move(mountedDatabasePath)) {
	while (!_root.empty() && _root.back() == '/')
		_root.pop_back();
}

FreshResult
FreshRecovery::inspect(const std::string &directory, FreshRecoveryListing &listing) const {
	// The requested directory can be a reference into the previous listing.
	const std::string relative = directory;
	listing = {};
	std::string path;
	struct stat status {};
	FreshResult resolved = resolveArtifact(_root, relative, true, path, status);
	if (!resolved)
		return resolved;

	DIR *dir = opendir(path.c_str());
	if (!dir)
		return FreshResult::failure(FreshStatus::FileSystemError, "cannot list recovery directory");
	while (true) {
		errno = 0;
		dirent *item = readdir(dir);
		if (!item)
			break;
		const std::string name = item->d_name;
		if (name == "." || name == "..")
			continue;
		if (!safeComponent(name) || !readStatus(path + "/" + name, status) ||
		    (!S_ISDIR(status.st_mode) && !S_ISREG(status.st_mode)) || status.st_size < 0 ||
		    static_cast<uintmax_t>(status.st_size) > SIZE_MAX) {
			++listing.skippedEntries;
			continue;
		}
		listing.entries.push_back({
		    .name = name,
		    .path = relative.empty() ? name : relative + "/" + name,
		    .isDirectory = S_ISDIR(status.st_mode),
		    .size = static_cast<size_t>(status.st_size),
		});
	}
	const int readError = errno;
	const int closeError = closedir(dir);
	if (readError != 0 || closeError != 0) {
		return FreshResult::failure(FreshStatus::FileSystemError, "incomplete recovery listing");
	}
	return FreshResult::success(
	    listing.skippedEntries ? "recovery listing skipped unsafe or unreadable entries"
	                           : "recovery directory listed",
	    listing.entries.size()
	);
}

FreshResult FreshRecovery::exportArtifact(const std::string &relative, Print &output) const {
	std::string path;
	struct stat status {};
	FreshResult resolved = resolveArtifact(_root, relative, false, path, status);
	if (!resolved)
		return resolved;
	if (status.st_size < 0 || static_cast<uintmax_t>(status.st_size) > SIZE_MAX) {
		return FreshResult::failure(FreshStatus::SizeLimitExceeded, "artifact size out of range");
	}
	FILE *file = fopen(path.c_str(), "rb");
	if (!file)
		return FreshResult::failure(FreshStatus::FileSystemError, "cannot open recovery artifact");

	uint8_t buffer[512];
	size_t written = 0;
	const size_t expected = static_cast<size_t>(status.st_size);
	while (size_t count = fread(buffer, 1, sizeof(buffer), file)) {
		if (count > expected - written) {
			fclose(file);
			return FreshResult::failure(
			    FreshStatus::FileSystemError,
			    "artifact grew during export",
			    written
			);
		}
		const size_t sent = output.write(buffer, count);
		written += sent;
		if (sent != count || output.getWriteError()) {
			fclose(file);
			return FreshResult::failure(
			    FreshStatus::FileSystemError,
			    "artifact output failed",
			    written
			);
		}
	}
	const bool complete = feof(file) && !ferror(file) && written == expected;
	if (fclose(file) != 0 || !complete) {
		return FreshResult::failure(
		    FreshStatus::FileSystemError,
		    "artifact read incomplete",
		    written
		);
	}
	return FreshResult::success("artifact exported", written);
}

FreshResult FreshRecovery::salvageSegment(
    const std::string &relative, const std::function<bool(size_t, const JsonDocument &)> &visitor
) const {
	using namespace FreshSegments;
	if (!visitor)
		return FreshResult::failure(FreshStatus::InvalidArgument, "missing salvage visitor");
	std::string path;
	struct stat status {};
	auto resolved = resolveArtifact(_root, relative, false, path, status);
	if (!resolved)
		return resolved;
	if (status.st_size <= 0 ||
	    static_cast<uintmax_t>(status.st_size) > FreshMaxPersistedPayloadBytes + FrameBytes) {
		return FreshResult::failure(FreshStatus::SizeLimitExceeded, "invalid segment size");
	}
	FreshBuffer bytes;
	if (!bytes.allocate(static_cast<size_t>(status.st_size))) {
		return FreshResult::failure(FreshStatus::OutOfMemory, "salvage segment buffer");
	}
	FILE *file = fopen(path.c_str(), "rb");
	if (!file)
		return FreshResult::failure(FreshStatus::FileSystemError, "cannot open segment");
	const auto read = fread(bytes.data(), 1, bytes.size(), file);
	if (fclose(file) != 0 || read != bytes.size()) {
		return FreshResult::failure(FreshStatus::FileSystemError, "incomplete salvage read");
	}

	size_t found = 0, offset = 0, validBytes = 0;
	while (bytes.size() - offset >= FrameBytes) {
		const uint8_t *frame = bytes.data() + offset;
		if (get32(frame) != Magic || get32(frame + 12) != FreshCRC32(frame, 12)) {
			++offset;
			continue;
		}
		const size_t size = get32(frame + 4);
		if (!size || size > bytes.size() - offset - FrameBytes ||
		    FreshCRC32(frame + FrameBytes, size) != get32(frame + 8)) {
			++offset;
			continue;
		}
		JsonDocument doc(&FreshJsonAllocator());
		const auto error = deserializeMsgPack(doc, frame + FrameBytes, size);
		if (error == DeserializationError::NoMemory || doc.overflowed()) {
			return FreshResult::failure(FreshStatus::OutOfMemory, "salvage decode", found);
		}
		if (!error && doc.is<JsonObjectConst>()) {
			if (!visitor(offset, doc))
				return FreshResult::failure(FreshStatus::Cancelled, "salvage cancelled", found);
			++found;
			validBytes += FrameBytes + size;
		}
		offset += FrameBytes + size;
	}
	if (validBytes != bytes.size()) {
		return FreshResult::failure(
		    FreshStatus::CorruptData,
		    "partial salvage: invalid bytes skipped",
		    found
		);
	}
	return FreshResult::success("segment records read", found);
}
