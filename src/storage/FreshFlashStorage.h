#pragma once

#include "../FreshStorage.h"

#if defined(ESP32)
#include <esp_partition.h>
#include <wear_levelling.h>
#endif

// The physical backend supplies a partition and owns its lifetime. Both flash
// backends use the same VFS, file registry, and filesystem lifecycle.
class FreshFlashStorage : public FreshStorage {
  public:
	FreshFileSystem fileSystem() const {
		return _fileSystem;
	}
	FreshStorageInfo info() const override;
	int nativeError() const override {
		return _nativeError;
	}

  protected:
	FreshFlashStorage(
	    FreshStorageType type,
	    const char *mountPath,
	    const char *partitionLabel,
	    size_t maxOpenFiles,
	    FreshFileSystem fileSystem,
	    size_t allocationUnitSize
	);
	FreshResult validateFilesystem() const;
	FreshResult mountPartition(bool allowFormat, bool growOnMount);
	FreshResult releaseFilesystem();

	std::string _partitionLabel;
#if defined(ESP32)
	const esp_partition_t *_partition = nullptr;
#endif
	mutable int _nativeError = 0;

  private:
	bool supportsFormat() const override {
		return true;
	}
	FreshResult formatBackend() override;
	FreshResult readInfoBackend(FreshStorageInfo &result) const override;
	FreshResult queryCapacity(FreshStorageInfo &result) const;

	FreshFileSystem _fileSystem;
	size_t _allocationUnitSize;
#if defined(ESP32)
	// Registration can outlive a failed format or mount verification.
	bool _registered = false;
	wl_handle_t _wlHandle = WL_INVALID_HANDLE;
#endif
};
