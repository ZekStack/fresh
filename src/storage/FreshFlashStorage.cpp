#include "FreshFlashStorage.h"

#include "../Fresh.h"

#if defined(ESP32)
#include <esp_littlefs.h>
#include <esp_vfs_fat.h>
#endif

#include <climits>
#include <cstring>

#if defined(ESP32)
namespace {

FreshResult flashFailure(
    esp_err_t error,
    const char *message,
    FreshStatus status = FreshStatus::FileSystemError
) {
	return FreshResult::failure(error == ESP_ERR_NO_MEM ? FreshStatus::OutOfMemory : status, message);
}

// WL may initialize metadata even when FatFS mount-time formatting is off.
// LittleFS v2 SPEC.md fixes the magic at offset 8 of a valid superblock.
// Check both copies before handing external media to WL.
esp_err_t checkForLittleFS(const esp_partition_t *partition) {
	constexpr size_t magicOffset = 8; // revision + first metadata tag
	char magic[8];
	for (size_t block = 0; block < 2; ++block) {
		const size_t offset = block * partition->erase_size + magicOffset;
		const esp_err_t read = esp_partition_read(partition, offset, magic, sizeof(magic));
		if (read != ESP_OK) return read;
		if (std::memcmp(magic, "littlefs", sizeof(magic)) == 0) return ESP_ERR_INVALID_STATE;
	}
	return ESP_OK;
}

} // namespace
#endif

FreshFlashStorage::FreshFlashStorage(
    FreshStorageType type,
    const char *mountPath,
    const char *partitionLabel,
    size_t maxOpenFiles,
    FreshFileSystem fileSystem,
    size_t allocationUnitSize
)
    : FreshStorage(type, mountPath, maxOpenFiles),
      _partitionLabel(partitionLabel ? partitionLabel : ""),
      _fileSystem(fileSystem),
      _allocationUnitSize(allocationUnitSize) {
}

FreshResult FreshFlashStorage::validateFilesystem() const {
	if (*mountPath() != '/' || mountPath()[1] == '\0') {
		return FreshResult::failure(FreshStatus::InvalidArgument, "flash mount path is invalid");
	}
	const size_t labelLimit = type() == FreshStorageType::SPIFlash ? 15 : 16;
	if (_partitionLabel.empty() || _partitionLabel.size() > labelLimit) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "flash partition label is invalid");
	}
	const size_t fileLimit = _fileSystem == FreshFileSystem::LittleFS ? UINT8_MAX : INT_MAX;
	if (maxOpenFiles() == 0 || maxOpenFiles() > fileLimit) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "flash max open files is out of range");
	}
	switch (_fileSystem) {
		case FreshFileSystem::LittleFS:
#if defined(CONFIG_LITTLEFS_MMAP_PARTITION)
			if (type() == FreshStorageType::SPIFlash) {
				return FreshResult::failure(
				    FreshStatus::UnsupportedOperation,
				    "external LittleFS requires CONFIG_LITTLEFS_MMAP_PARTITION disabled"
				);
			}
#endif
			break;
		case FreshFileSystem::FatFS:
			if (_allocationUnitSize == 0 || _allocationUnitSize > 128 * 1024) {
				return FreshResult::failure(FreshStatus::InvalidArgument, "invalid FatFS allocation unit size");
			}
			break;
		default:
			return FreshResult::failure(FreshStatus::UnsupportedOperation, "unsupported flash filesystem");
	}
	return FreshResult::success("flash filesystem configuration valid");
}

FreshResult FreshFlashStorage::mountPartition(bool allowFormat, bool growOnMount) {
#if !defined(ESP32)
	return FreshResult::failure(FreshStatus::UnsupportedOperation, "flash storage requires ESP32");
#else
	if (!_partition) {
		return FreshResult::failure(FreshStatus::StorageUnavailable, "missing flash partition");
	}
	// LittleFS needs a metadata pair. IDF wear levelling reserves at least
	// four sectors for state, configuration and the spare block.
	const size_t minimumBlocks = _fileSystem == FreshFileSystem::LittleFS ? 2 : 5;
	if (!_partition->erase_size || _partition->size / _partition->erase_size < minimumBlocks) {
		return FreshResult::failure(FreshStatus::InvalidArgument, "flash partition is too small");
	}

	if (_fileSystem == FreshFileSystem::LittleFS) {
		// joltwallet 1.23.4 looks up partitions by address, even across chips.
		if (esp_littlefs_partition_mounted(_partition)) {
			_nativeError = ESP_ERR_INVALID_STATE;
			return FreshResult::failure(FreshStatus::Busy, "LittleFS partition address already mounted");
		}
		esp_vfs_littlefs_conf_t config = {};
		config.base_path = mountPath();
		config.partition = _partition;
		config.format_if_mount_failed = allowFormat;
		config.grow_on_mount = growOnMount;

		_nativeError = esp_vfs_littlefs_register(&config);
		if (_nativeError != ESP_OK) {
			return flashFailure(_nativeError, "failed to mount LittleFS", FreshStatus::StorageUnavailable);
		}
		_registered = true;
		if (!esp_littlefs_partition_mounted(_partition)) {
			_nativeError = ESP_ERR_INVALID_STATE;
			return FreshResult::failure(FreshStatus::StorageUnavailable, "LittleFS mount verification failed");
		}
	} else {
		if (type() == FreshStorageType::SPIFlash && !allowFormat) {
			_nativeError = checkForLittleFS(_partition);
			if (_nativeError != ESP_OK) {
				return flashFailure(
				    _nativeError,
				    _nativeError == ESP_ERR_INVALID_STATE
				        ? "refusing to mount a LittleFS volume as FatFS"
				        : "failed to inspect flash before wear levelling"
				);
			}
		}
		esp_vfs_fat_mount_config_t config = {};
		config.format_if_mount_failed = allowFormat;
		config.max_files = static_cast<int>(maxOpenFiles());
		config.allocation_unit_size = _allocationUnitSize;
		_nativeError = esp_vfs_fat_spiflash_mount_rw_wl(
		    mountPath(), _partitionLabel.c_str(), &config, &_wlHandle
		);
		if (_nativeError != ESP_OK) {
			return flashFailure(_nativeError, "failed to mount flash FatFS", FreshStatus::StorageUnavailable);
		}
		_registered = true;
	}
	return FreshResult::success("flash filesystem mounted");
#endif
}

FreshResult FreshFlashStorage::releaseFilesystem() {
#if defined(ESP32)
	if (_registered) {
		_nativeError = _fileSystem == FreshFileSystem::LittleFS
		                   ? esp_vfs_littlefs_unregister_partition(_partition)
		                   : esp_vfs_fat_spiflash_unmount_rw_wl(mountPath(), _wlHandle);
		if (_nativeError != ESP_OK) return flashFailure(_nativeError, "failed to unmount flash filesystem");
		_registered = false;
		_wlHandle = WL_INVALID_HANDLE;
	} else if (_wlHandle != WL_INVALID_HANDLE) {
		// IDF can acquire WL before FatFS registration fails.
		_nativeError = wl_unmount(_wlHandle);
		if (_nativeError != ESP_OK) return flashFailure(_nativeError, "failed to release wear levelling");
		_wlHandle = WL_INVALID_HANDLE;
	}
#endif
	return FreshResult::success("flash filesystem released");
}

FreshStorageInfo FreshFlashStorage::info() const {
	FreshStorageInfo result;
	(void)readInfo(result);
	return result;
}

FreshResult FreshFlashStorage::readInfoBackend(FreshStorageInfo &result) const {
	if (!isMounted()) return FreshResult::failure(FreshStatus::StorageUnavailable, "flash is not mounted");
	return queryCapacity(result);
}

FreshResult FreshFlashStorage::queryCapacity(FreshStorageInfo &result) const {
#if !defined(ESP32)
	return FreshResult::failure(FreshStatus::UnsupportedOperation, "flash storage requires ESP32");
#else
	if (!_registered) return FreshResult::failure(FreshStatus::StorageUnavailable, "flash is not registered");
	if (_fileSystem == FreshFileSystem::LittleFS) {
		size_t total = 0;
		size_t used = 0;
		_nativeError = esp_littlefs_partition_info(_partition, &total, &used);
		if (_nativeError != ESP_OK) return flashFailure(_nativeError, "failed to query LittleFS");
		result.totalBytes = total;
		result.usedBytes = used;
		result.freeBytes = total > used ? total - used : 0;
	} else {
		uint64_t total = 0;
		uint64_t free = 0;
		_nativeError = esp_vfs_fat_info(mountPath(), &total, &free);
		if (_nativeError != ESP_OK) return flashFailure(_nativeError, "failed to query flash FatFS");
		result.totalBytes = total;
		result.freeBytes = free;
		result.usedBytes = total > free ? total - free : 0;
	}
	return FreshResult::success("flash capacity read");
#endif
}

FreshResult FreshFlashStorage::formatBackend() {
#if !defined(ESP32)
	return FreshResult::failure(FreshStatus::UnsupportedOperation, "flash storage requires ESP32");
#else
	if (!_registered) return FreshResult::failure(FreshStatus::StorageUnavailable, "flash is not registered");
	if (_fileSystem == FreshFileSystem::LittleFS) {
		_nativeError = esp_littlefs_format_partition(_partition);
		if (_nativeError != ESP_OK) {
			if (esp_littlefs_partition_mounted(_partition)) setState(FreshStorageState::Mounted);
			return flashFailure(_nativeError, "failed to format LittleFS");
		}
		if (!esp_littlefs_partition_mounted(_partition)) {
			_nativeError = ESP_ERR_INVALID_STATE;
			return FreshResult::failure(FreshStatus::StorageUnavailable, "LittleFS was not remounted");
		}
	} else {
		esp_vfs_fat_mount_config_t config = {};
		config.max_files = static_cast<int>(maxOpenFiles());
		config.allocation_unit_size = _allocationUnitSize;
		const esp_err_t formatted = esp_vfs_fat_spiflash_format_cfg_rw_wl(
		    mountPath(), _partitionLabel.c_str(), &config
		);
		// IDF recycles the VFS and WL handle if remount fails. A capacity
		// read error alone does not mean that ownership was released.
		FreshStorageInfo verified;
		FreshResult inspected = queryCapacity(verified);
		if (!inspected && _nativeError == ESP_ERR_INVALID_STATE) {
			_registered = false;
			_wlHandle = WL_INVALID_HANDLE;
		}
		if (formatted != ESP_OK) {
			_nativeError = formatted;
			if (inspected) setState(FreshStorageState::Mounted);
			return flashFailure(formatted, "failed to format flash FatFS");
		}
		if (!inspected) return inspected;
		return FreshResult::success("flash FatFS formatted");
	}
	FreshStorageInfo verified;
	FreshResult inspected = queryCapacity(verified);
	if (!inspected) return inspected;
	return FreshResult::success("LittleFS formatted");
#endif
}
