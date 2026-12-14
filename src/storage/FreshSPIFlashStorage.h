#pragma once

#include "FreshFlashStorage.h"

#include <cstdint>
#include <string>

#if defined(ESP32)
#include <esp_flash.h>
#endif

// The ESP-IDF flash driver owns QE negotiation and command/address encoding.
enum class FreshSPIFlashReadMode : uint8_t {
    FastRead,
    QuadIO,
};

struct FreshSPIFlashConfig {
	const char *mountPath = "/fresh-flash";
	const char *partitionLabel = "fresh-flash";
	size_t maxOpenFiles = 8;
	size_t allocationUnitSize = 4 * 1024;
	bool formatIfBlank = false;
	bool formatOnMountFailure = false;

#if defined(ESP32)
	spi_host_device_t host = SPI2_HOST;
	gpio_num_t chipSelectPin = GPIO_NUM_NC;
	gpio_num_t clockPin = GPIO_NUM_NC;
	gpio_num_t mosiPin = GPIO_NUM_NC;
	gpio_num_t misoPin = GPIO_NUM_NC;
    gpio_num_t quadWpPin = GPIO_NUM_NC;
    gpio_num_t quadHdPin = GPIO_NUM_NC;
#else
	int host = 0;
	int chipSelectPin = -1;
	int clockPin = -1;
	int mosiPin = -1;
	int misoPin = -1;
    int quadWpPin = -1;
    int quadHdPin = -1;
#endif

	uint32_t frequencyHz = 20'000'000;
    FreshSPIFlashReadMode readMode = FreshSPIFlashReadMode::FastRead;
	FreshSPIBusOwnership busOwnership = FreshSPIBusOwnership::Managed;
	size_t partitionOffset = 0;
	// Zero uses the remainder of the detected flash chip after partitionOffset.
	size_t partitionSize = 0;
	FreshFileSystem fileSystem = FreshFileSystem::FatFS;
	bool growOnMount = false;
};

class FreshSPIFlashStorage final : public FreshFlashStorage {
  public:
	explicit FreshSPIFlashStorage(
	    const FreshSPIFlashConfig &config = FreshSPIFlashConfig()
	);

	const char *name() const override;
	uint32_t flashId() const {
		return _flashId;
	}
	uint32_t flashSizeBytes() const {
		return _flashSizeBytes;
	}

  private:
	FreshResult mount() override;
	FreshResult unmount() override;
	FreshResult validateConfig() const;
	FreshResult initializeManagedSPIBus();
	FreshResult attachFlash();
	FreshResult registerPartition();
	FreshResult inspectPartitionBlank(bool &blank) const;
	FreshResult mountFilesystem();
	FreshResult releasePartition();
	FreshResult releaseFlash();
	FreshResult releaseManagedSPIBus();
	FreshResult cleanupMountFailure(const FreshResult &failure, int nativeError);

	FreshSPIFlashConfig _config;
#if defined(ESP32)
	esp_flash_t *_flash = nullptr;
#endif
	bool _spiBusInitialized = false;
	uint32_t _flashId = 0;
	uint32_t _flashSizeBytes = 0;
};
