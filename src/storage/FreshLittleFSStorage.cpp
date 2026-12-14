#include "FreshLittleFSStorage.h"

#include "../Fresh.h"

#if defined(ESP32)
#include <esp_flash.h>
#endif

FreshLittleFSStorage::FreshLittleFSStorage(const FreshLittleFSConfig &config)
    : FreshFlashStorage(
          FreshStorageType::InternalFlash, config.mountPath, config.partitionLabel,
          config.maxOpenFiles, config.fileSystem, config.allocationUnitSize
      ),
      _config(config) {
}

const char *FreshLittleFSStorage::name() const {
	return fileSystem() == FreshFileSystem::LittleFS ? "LittleFS" : "Internal Flash (FatFS)";
}

FreshResult FreshLittleFSStorage::mount() {
	if (isMounted()) return FreshResult::success("internal flash already mounted");
	FreshResult validated = validateFilesystem();
	if (!validated) {
		setState(FreshStorageState::Error);
		return validated;
	}
#if !defined(ESP32)
	setState(FreshStorageState::Error);
	return FreshResult::failure(FreshStatus::UnsupportedOperation, "internal flash requires ESP32");
#else
	setState(FreshStorageState::Mounting);
	_partition = esp_partition_find_first(
	    ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, _partitionLabel.c_str()
	);
	if (!_partition || _partition->flash_chip != esp_flash_default_chip) {
		_nativeError = ESP_ERR_NOT_FOUND;
		setState(FreshStorageState::Error);
		return FreshResult::failure(FreshStatus::StorageUnavailable, "internal flash partition not found");
	}
	if ((fileSystem() == FreshFileSystem::FatFS) !=
	    (_partition->subtype == ESP_PARTITION_SUBTYPE_DATA_FAT)) {
		setState(FreshStorageState::Error);
		return FreshResult::failure(FreshStatus::InvalidArgument, "incompatible flash partition subtype");
	}
	FreshResult result = mountPartition(_config.formatOnMountFailure, _config.growOnMount);
	if (!result) {
		const int error = _nativeError;
		FreshResult released = releaseFilesystem();
		setState(FreshStorageState::Error);
		if (!released) return released;
		_nativeError = error;
		return result;
	}
	setState(FreshStorageState::Mounted);
	return result;
#endif
}

FreshResult FreshLittleFSStorage::unmount() {
	FreshResult canUnmount = validateCanUnmount();
	if (!canUnmount) return canUnmount;

	setState(FreshStorageState::Unmounting);
	FreshResult result = releaseFilesystem();
	setState(result ? FreshStorageState::Uninitialized : FreshStorageState::Error);
	return result;
}
