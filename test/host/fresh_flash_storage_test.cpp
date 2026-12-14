#include "Fresh.h"
#include "FreshSPIFlashStorage.h"

int main() {
	FreshSPIFlashConfig config;
	config.chipSelectPin = 1;
	config.clockPin = 2;
	config.mosiPin = 3;
	config.misoPin = 4;
	config.formatIfBlank = true;
	assert(config.fileSystem == FreshFileSystem::FatFS);
#ifdef CONFIG_LITTLEFS_MMAP_PARTITION
	config.fileSystem = FreshFileSystem::LittleFS;
	assert(FreshSPIFlashStorage(config).mount().status == FreshStatus::UnsupportedOperation);
	assert(mock.sequence.empty());
	config.fileSystem = FreshFileSystem::FatFS;
	FreshSPIFlashStorage fat(config);
	assert(fat.mount() && fat.unmount());
	puts("Fresh external LittleFS mmap guard passed");
	return 0;
#endif
	for (auto fs : {FreshFileSystem::FatFS, FreshFileSystem::LittleFS}) {
		config.fileSystem = fs;
		const bool lfs = fs == FreshFileSystem::LittleFS;
		mock = {};
		FreshSPIFlashStorage volume(config);
		assert(volume.mount());
		assert(mock.allowFormat && mock.bytesRead == mock.data.size());
		assert(mock.partition.subtype == (lfs ? ESP_PARTITION_SUBTYPE_DATA_LITTLEFS : ESP_PARTITION_SUBTYPE_DATA_FAT));
		auto info = volume.info();
		assert(info.type == FreshStorageType::SPIFlash && info.state == FreshStorageState::Mounted);
		assert(info.totalBytes == (lfs ? 65536 : 49152) && info.usedBytes == 8192);
		assert(info.freeBytes == info.totalBytes - info.usedBytes);
		assert(volume.format() && volume.isMounted());
		assert(volume.unmount());
		assert(mock.sequence == (lfs
		    ? "bus attach register lfs reset-lfs unregister-lfs deregister detach free "
		    : "bus attach register fat reset-fat unregister-fat deregister detach free "));

		mock = {};
		mock.data.back() = 0;
		mock.mountError = ESP_FAIL;
		assert(!volume.mount() && volume.nativeError() == ESP_FAIL);
		assert(!mock.allowFormat && mock.bytesRead >= mock.data.size());
		assert(mock.sequence == (lfs
		    ? "bus attach register lfs deregister detach free "
		    : "bus attach register fat wl deregister detach free "));

		mock = {};
		mock.data.front() = 0;
		config.formatOnMountFailure = true;
		FreshSPIFlashStorage destructive(config);
		assert(destructive.mount() && mock.allowFormat && destructive.unmount());
		config.formatOnMountFailure = false;

		mock = {};
		mock.readError = ESP_FAIL;
		assert(!volume.mount() && volume.nativeError() == ESP_FAIL);
		assert(mock.sequence == "bus attach register deregister detach free ");

		mock = {};
		assert(volume.mount());
		mock.infoError = ESP_FAIL;
		assert(!volume.readInfo(info) && info.nativeError == ESP_FAIL && info.totalBytes == 0);
		assert(!volume.format() && volume.state() == FreshStorageState::Error);
		assert(volume.unmount());
		assert(mock.sequence.find("unregister-") != std::string::npos);

		mock = {};
		assert(volume.mount());
		mock.remount = false;
		mock.formatError = ESP_ERR_NO_MEM;
		assert(volume.format().status == FreshStatus::OutOfMemory && !volume.isMounted());
		assert(volume.unmount());
		assert((mock.sequence.find("unregister-") != std::string::npos) == lfs);

		mock = {};
		mock.internal = true;
		mock.partition.flash_chip = &builtin;
		mock.partition.subtype = lfs ? ESP_PARTITION_SUBTYPE_DATA_LITTLEFS : ESP_PARTITION_SUBTYPE_DATA_FAT;
		FreshInternalFlashConfig internal;
		internal.fileSystem = fs;
		FreshInternalFlashStorage builtinVolume(internal);
		assert(builtinVolume.mount() && builtinVolume.format() && builtinVolume.unmount());
		assert(mock.sequence == (lfs ? "lfs reset-lfs unregister-lfs " : "fat reset-fat unregister-fat "));
	}

	mock = {};
	mock.mounted = true;
	assert(FreshSPIFlashStorage(config).mount().status == FreshStatus::Busy);
	assert(mock.mounted && mock.sequence == "bus attach register deregister detach free ");

	mock = {};
	config.fileSystem = FreshFileSystem::FatFS;
	std::memcpy(mock.data.data() + SPI_FLASH_SEC_SIZE + 8, "littlefs", 8);
	FreshSPIFlashStorage mismatch(config);
	assert(!mismatch.mount() && mock.sequence == "bus attach register deregister detach free ");

	mock = {};
	config.fileSystem = FreshFileSystem::LittleFS;
	config.allocationUnitSize = 0;
	config.busOwnership = FreshSPIBusOwnership::External;
	FreshSPIFlashStorage shared(config);
	assert(shared.mount());
	mock.unmountError = ESP_FAIL;
	assert(!shared.unmount() && mock.sequence == "attach register lfs unregister-lfs ");
	mock.unmountError = 0;
	assert(shared.unmount() && mock.sequence.ends_with("unregister-lfs deregister detach "));

	mock = {};
	config.fileSystem = static_cast<FreshFileSystem>(255);
	assert(FreshSPIFlashStorage(config).mount().status == FreshStatus::UnsupportedOperation);
	assert(mock.sequence.empty());
	puts("Fresh flash filesystem tests passed");
}
