# Storage

Fresh uses an object-based storage API. `FreshConfig` configures database behavior only; the storage backend configures mounting, filesystem options, media transport, pins, and bus ownership.

## Initialization

The default overload creates and owns a default LittleFS backend:

```cpp
Fresh db;
FreshResult result = db.init("/fresh");
```

Explicit storage is passed as an rvalue and becomes owned by Fresh:

```cpp
FreshConfig config;

FreshLittleFSConfig storageConfig;
storageConfig.partitionLabel = "spiffs";
storageConfig.mountPath = "/littlefs";
storageConfig.maxOpenFiles = 12;

FreshResult result = db.init(
    "/fresh",
    config,
    FreshLittleFSStorage(storageConfig)
);
```

A named backend must be moved:

```cpp
FreshLittleFSStorage storage(storageConfig);
FreshResult result = db.init(
    "/fresh",
    config,
    std::move(storage)
);
```

Fresh mounts the backend during `init()`, uses it for database and application files, unmounts it during `deinit()`, and destroys it with the database. There is no borrowed-storage initialization mode.

## Application files

Use `db.storage()` for files outside the protected database root:

```cpp
FreshResult directory = db.storage().ensureDirectory("/backups");

const uint8_t bytes[] = {1, 2, 3, 4};
FreshResult written = db.storage().writeFile(
    "/backups/config.bin",
    bytes,
    sizeof(bytes)
);

bool exists = db.storage().exists("/backups/config.bin");
```

For streaming and large files, use `FreshFile`:

```cpp
FreshFile file;
FreshResult opened = db.storage().open(
    "/backups/system.fresh",
    FreshOpenMode::Write,
    file
);
if (!opened) return;

file.write(buffer, length);
FreshResult committed = file.syncAndClose();
```

The storage facade provides:

- `available()`
- `open()`
- `exists()`
- `fileSize()`
- `ensureDirectory()` and `createDirectory()`
- `removeFile()` and `removeDirectory()`
- `rename()`
- `listDirectory()`
- `writeFile()` and `readFile()`
- `info()`

The configured database root is protected. When Fresh is initialized at `/fresh`, application calls cannot open, remove, rename, or enumerate `/fresh` or any child below it. Use sibling paths such as `/backups`, `/uploads`, or `/configuration`.

Open application files are tracked. `deinit()` returns `FreshStatus::Busy` while a `FreshFile` remains open. Each `FreshFile` serializes its own operations with a mutex, and the database lifecycle prevents new application files while shutdown is in progress.

`readFile()` is a complete-file helper. It returns `FreshStatus::SizeLimitExceeded` without copying a prefix when the supplied buffer is too small; `affectedCount` reports the required capacity. Use `FreshFile` for streaming or files that may exceed the available buffer.

Copied storage facades fail safely after their backend is deinitialized or destroyed. A facade retained across a successful `deinit()` remains detached if a later `init()` installs a new backend; request a new facade with `db.storage()`.

Replacement rename never pre-deletes the target. Identical normalized source and target paths are a successful no-op. A failed replacement preserves the previous target. Custom backends must provide the same guarantee.

## Logical and physical paths

Storage APIs use logical absolute paths. The backend adds its ESP-IDF VFS mount point.

```text
LittleFS mount:    /littlefs
Fresh database:    /fresh
Application file:  /backups/system.fresh

Physical VFS paths:
/littlefs/fresh/...
/littlefs/backups/system.fresh
```

Switching to SD, eMMC, or external SPI flash changes the physical mount point, not database or application paths.

## Filesystem selection

| Medium | Config | Default | Other supported choice |
| --- | --- | --- | --- |
| Internal flash | `FreshInternalFlashConfig` | `FreshFileSystem::LittleFS` | `FreshFileSystem::FatFS` |
| External SPI NOR | `FreshSPIFlashConfig` | `FreshFileSystem::FatFS` | `FreshFileSystem::LittleFS` |
| SD over SPI or SDMMC | `FreshSDConfig` | `FreshFileSystem::FatFS` | None |
| eMMC | `FreshEMMCConfig` | `FreshFileSystem::FatFS` | None |

Set `config.fileSystem` before initialization. Selecting LittleFS for SD or eMMC returns `FreshStatus::UnsupportedOperation` before the bus or card is touched. Existing mounts keep their defaults. Changing the selector does not convert an existing filesystem. Back up the volume before changing formats.

## Internal flash

`FreshLittleFSStorage` and `FreshLittleFSConfig` remain available. The equivalent names `FreshInternalFlashStorage` and `FreshInternalFlashConfig` describe the medium for both filesystems. Both use an internal RAM sync-task stack.

```cpp
FreshLittleFSConfig storageConfig;
storageConfig.partitionLabel = "spiffs";
storageConfig.mountPath = "/littlefs";
storageConfig.maxOpenFiles = 12;
storageConfig.formatOnMountFailure = false;
storageConfig.growOnMount = true;

db.init(
    "/fresh",
    FreshConfig(),
    FreshLittleFSStorage(storageConfig)
);
```

For wear-levelled FatFS, select an internal partition with data subtype `fat` and its own label.

```cpp
FreshInternalFlashConfig storageConfig;
storageConfig.fileSystem = FreshFileSystem::FatFS;
storageConfig.partitionLabel = "storage";
storageConfig.mountPath = "/storage";
db.init("/fresh", FreshConfig(), FreshInternalFlashStorage(storageConfig));
```

Fresh does not include or synchronize Arduino's global `LittleFS` object. Application files should use `db.storage()`.

## SD over SPI

`FreshSDStorage` supports SDSPI through ESP-IDF.

```cpp
FreshSDConfig storageConfig;
storageConfig.interface = FreshSDInterface::SPI;
storageConfig.mountPath = "/sd";
storageConfig.maxOpenFiles = 8;
storageConfig.formatOnMountFailure = false;

storageConfig.spi.host = SPI2_HOST;
storageConfig.spi.chipSelectPin = GPIO_NUM_10;
storageConfig.spi.clockPin = GPIO_NUM_12;
storageConfig.spi.mosiPin = GPIO_NUM_11;
storageConfig.spi.misoPin = GPIO_NUM_13;
storageConfig.spi.frequencyHz = 10'000'000;
storageConfig.spi.busOwnership = FreshSPIBusOwnership::Managed;

db.init(
    "/fresh",
    FreshConfig(),
    FreshSDStorage(storageConfig)
);
```

`Managed` initializes and releases the SPI bus. `External` assumes the application already initialized the selected bus and never releases it.

Fresh does not include or synchronize Arduino's global `SD` object.

## SDMMC

`FreshSDStorage` also supports SD cards connected to an ESP-IDF SDMMC host:

```cpp
FreshSDConfig storageConfig;
storageConfig.interface = FreshSDInterface::SDMMC;
storageConfig.mountPath = "/sd";
storageConfig.sdmmc.slot = SDMMC_HOST_SLOT_0;
storageConfig.sdmmc.oneBitMode = false;
storageConfig.sdmmc.powerMode = FreshSDMMCPowerMode::OnChipLDO;
storageConfig.sdmmc.ldoChannel = 4;

storageConfig.sdmmc.clockPin = GPIO_NUM_43;
storageConfig.sdmmc.commandPin = GPIO_NUM_44;
storageConfig.sdmmc.data0Pin = GPIO_NUM_39;
storageConfig.sdmmc.data1Pin = GPIO_NUM_40;
storageConfig.sdmmc.data2Pin = GPIO_NUM_41;
storageConfig.sdmmc.data3Pin = GPIO_NUM_42;

db.init(
    "/fresh",
    FreshConfig(),
    FreshSDStorage(storageConfig)
);
```

These slot-0 pins and LDO channel match the onboard TF-card interface on the Waveshare ESP32-P4-Module-DEV-KIT. Slot 1 is used by the onboard ESP32-C6 SDIO connection and must not also be assigned to the TF card. Fresh creates the ESP-IDF SDMMC power-control handle before mounting and releases it after unmounting. The application must still enable the board's active-low GPIO 45 card-power gate before `db.init()`:

```cpp
gpio_set_level(GPIO_NUM_45, 0);
gpio_set_direction(GPIO_NUM_45, GPIO_MODE_OUTPUT);
```

Leave `powerMode` at `External` and `ldoChannel` at `-1` when SDMMC I/O power is managed outside Fresh. On-chip LDO mode fails with `FreshStatus::UnsupportedOperation` on targets that do not provide the ESP-IDF SDMMC LDO driver.

SD and eMMC volumes use FAT. An existing FAT32 card mounts without conversion. Set `formatOnMountFailure = true` only when destructive first-boot recovery is intentional, or call `Fresh::format()` on an initialized database to recreate the complete volume explicitly.

`FreshStorageInfo` reports total, used, and free capacity with 64-bit byte counters, including on 32-bit ESP32 targets. FAT volumes larger than 4 GiB are therefore reported without saturating at `SIZE_MAX`.

Fresh does not include or synchronize Arduino's global `SD_MMC` object.

## eMMC

Include the dedicated backend:

```cpp
#include <FreshEMMCStorage.h>
```

Then configure its SDMMC connection:

```cpp
FreshEMMCConfig storageConfig;
storageConfig.mountPath = "/emmc";
storageConfig.slot = 1;
storageConfig.busWidth = 8;
storageConfig.frequencyHz = 20'000'000;
storageConfig.formatOnMountFailure = false;

// Set clock, command, and data0-data7 when custom GPIO routing is used.

db.init(
    "/fresh",
    FreshConfig(),
    FreshEMMCStorage(storageConfig)
);
```

The backend supports 1-, 4-, and 8-bit widths. Board-specific power and reset sequencing remains outside Fresh and must complete before initialization.

## External SPI NOR flash

Include the dedicated backend:

```cpp
#include <FreshSPIFlashStorage.h>
```

Fresh attaches the SPI NOR chip with the ESP-IDF `esp_flash` driver and registers the selected range as a dynamic data partition. To use LittleFS on a new chip, set the selector explicitly.

```cpp
FreshSPIFlashConfig storageConfig;
storageConfig.fileSystem = FreshFileSystem::LittleFS;
storageConfig.mountPath = "/flash";
storageConfig.partitionLabel = "fresh-flash";
storageConfig.maxOpenFiles = 16;
storageConfig.formatIfBlank = true;
storageConfig.formatOnMountFailure = false;

storageConfig.host = SPI2_HOST;
storageConfig.chipSelectPin = GPIO_NUM_10;
storageConfig.clockPin = GPIO_NUM_12;
storageConfig.mosiPin = GPIO_NUM_11;
storageConfig.misoPin = GPIO_NUM_13;
storageConfig.frequencyHz = 20'000'000;
storageConfig.busOwnership = FreshSPIBusOwnership::Managed;

db.init(
    "/fresh",
    FreshConfig(),
    FreshSPIFlashStorage(storageConfig)
);
```

`Managed` initializes and releases the SPI bus. `External` attaches the flash device to a bus initialized by the application and never frees the bus. Fresh owns the device, partition and filesystem mount in both modes. It unmounts the filesystem before deregistering the partition and detaching the device.

- LittleFS uses the registered `esp_partition_t` directly for mounting, capacity queries, formatting and teardown. It performs its own wear levelling. The component must support the partition APIs, as joltwallet LittleFS 1.23.4 does. Disable `CONFIG_LITTLEFS_MMAP_PARTITION` for external NOR. Fresh rejects this combination when memory mapping is enabled. Version 1.23.4 identifies mounted partitions by address, so concurrent LittleFS volumes on different chips need distinct offsets. Set `growOnMount` to expand a smaller LittleFS volume to the partition size.
- To use FatFS, set `storageConfig.fileSystem = FreshFileSystem::FatFS`. ESP-IDF manages wear levelling and uses `allocationUnitSize` (4096 bytes by default) when formatting. Fresh checks for LittleFS superblock signatures before starting wear levelling unless formatting is authorized. This check cannot identify every damaged or unrelated filesystem. Use only a dedicated partition because ESP-IDF may initialize wear-levelling metadata during the mount attempt.

The backend defaults to single-I/O fast reads and therefore only requires clock, MOSI, MISO, and a dedicated chip-select. Select native quad-I/O reads for a compatible flash chip:

```cpp
storageConfig.readMode = FreshSPIFlashReadMode::QuadIO;
storageConfig.quadWpPin = GPIO_NUM_14;
storageConfig.quadHdPin = GPIO_NUM_15;
```

In `Managed` mode, Fresh configures the additional WP/HD signals itself and rejects invalid or duplicate GPIO assignments. In `External` bus mode, the application must initialize the SPI bus with `quadwp_io_num` and `quadhd_io_num` before mounting; Fresh still selects QIO for its attached flash device.

ESP-IDF's external-flash driver negotiates flash capabilities, including Quad Enable where supported. Verify the particular vendor driver, JEDEC identity and real access above 16 MiB for devices larger than 128 Mbit. Fresh does not force QPI command mode or change the primary boot flash.

`partitionOffset` and `partitionSize` select a sector-aligned region of the chip; a zero partition size uses the remainder of the detected device.

`formatIfBlank` is a provisioning option. With `formatOnMountFailure = false`, Fresh authorizes mount-time formatting only after verifying that every byte in the selected raw partition is erased (`0xFF`). A read error stops initialization. Both formatting flags default to false. Enabling `formatOnMountFailure` allows destructive recovery even on nonblank media.

To reset an initialized volume, call `db.format()`. This recreates the selected filesystem, removes database and application files, verifies the remount and capacity, and starts an empty database. A filesystem format does not securely erase every raw flash block.

External SPI flash is unconstrained for sync-task stack placement; applications may use PSRAM-backed task stacks when their platform supports them.

### Flash driver tests

With `ARDUINOJSON_DIR` pointing to the ArduinoJson 7.4.3 `src` directory, run `python3 test/host/test_flash_storage.py` from the repository root. This exercises the production flash drivers against simulated ESP-IDF calls, including a build with LittleFS memory mapping enabled. Test power loss, actual flash geometry and bus timing on the target board.

## Custom backends

A custom backend derives from `FreshStorage` and implements mount, unmount, capacity reporting, and file/directory primitives. Fresh owns the backend object, while the underlying medium may live independently.

For an in-memory test backend, keep the volume outside the backend:

```cpp
MemoryVolume volume;

db.init(
    "/fresh",
    FreshConfig(),
    MemoryStorage(volume)
);
```

After `deinit()`, another `MemoryStorage(volume)` can mount the same external volume. This mirrors real hardware: Fresh owns the driver/backend object, not the physical flash chip or card.

## Failure and removal behavior

Fresh fails closed when storage operations fail. Short writes, read failures, sync failures, close failures, capacity-query failures, and unavailable media are returned as `FreshResult` failures.

Automatic removable-media remount and hot-swap recovery are not implemented. Applications should treat card removal while Fresh is active as a storage failure and perform a controlled shutdown or restart before reinitializing the backend.
