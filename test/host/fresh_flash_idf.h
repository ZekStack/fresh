#pragma once

#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using gpio_num_t = int;
using spi_host_device_t = int;
using esp_err_t = int;
using wl_handle_t = int;
using sd_pwr_ctrl_handle_t = void *;
struct sdmmc_card_t {};
struct esp_flash_t {};
constexpr int SPI2_HOST = 1, GPIO_NUM_NC = -1, GPIO_PIN_COUNT = 64;
constexpr int SPI_DMA_CH_AUTO = 0, SPI_FLASH_SEC_SIZE = 4096, SPI_FLASH_QIO = 1, SPI_FLASH_FASTRD = 2;
constexpr int ESP_OK = 0, ESP_FAIL = -1, ESP_ERR_INVALID_STATE = 2, ESP_ERR_NO_MEM = 3;
constexpr int ESP_ERR_NOT_FOUND = 4, WL_INVALID_HANDLE = -1;
constexpr int ESP_PARTITION_TYPE_DATA = 1, ESP_PARTITION_SUBTYPE_ANY = 255;
constexpr int ESP_PARTITION_SUBTYPE_DATA_FAT = 129, ESP_PARTITION_SUBTYPE_DATA_LITTLEFS = 131;

struct spi_bus_config_t {
	int mosi_io_num, miso_io_num, sclk_io_num, quadwp_io_num, quadhd_io_num, max_transfer_sz;
};
struct esp_flash_spi_device_config_t {
	int host_id, cs_io_num, io_mode, input_delay_ns, cs_id, freq_mhz;
};
struct esp_partition_t {
	esp_flash_t *flash_chip;
	size_t size, erase_size;
	int subtype;
};
struct esp_vfs_littlefs_conf_t {
	const char *base_path, *partition_label;
	const esp_partition_t *partition;
	bool format_if_mount_failed, grow_on_mount;
};
struct esp_vfs_fat_mount_config_t {
	bool format_if_mount_failed;
	int max_files;
	size_t allocation_unit_size;
};

inline esp_flash_t chip, builtin;
inline esp_flash_t *esp_flash_default_chip = &builtin;
struct FlashMock {
	std::vector<uint8_t> data = std::vector<uint8_t>(64 * 1024, 0xff);
	esp_partition_t partition{&chip, data.size(), SPI_FLASH_SEC_SIZE, 0};
	std::string sequence;
	bool internal = false, mounted = false, allowFormat = false, remount = true;
	int readError = 0, mountError = 0, infoError = 0, formatError = 0, unmountError = 0;
	size_t bytesRead = 0;
};
inline FlashMock mock;

inline bool GPIO_IS_VALID_GPIO(int) { return true; }
inline bool GPIO_IS_VALID_OUTPUT_GPIO(int) { return true; }
inline int spi_bus_initialize(int, const spi_bus_config_t *, int) { mock.sequence += "bus "; return 0; }
inline int spi_bus_free(int) { mock.sequence += "free "; return 0; }
inline int spi_bus_add_flash_device(esp_flash_t **out, const esp_flash_spi_device_config_t *) {
	*out = &chip;
	mock.sequence += "attach ";
	return 0;
}
inline int spi_bus_remove_flash_device(esp_flash_t *) { mock.sequence += "detach "; return 0; }
inline int esp_flash_init(esp_flash_t *) { return 0; }
inline int esp_flash_read_id(esp_flash_t *, uint32_t *id) { *id = 123; return 0; }
inline int esp_flash_get_size(esp_flash_t *, uint32_t *size) { *size = mock.data.size(); return 0; }
inline const esp_partition_t *esp_partition_find_first(int, int, const char *) {
	return mock.internal ? &mock.partition : nullptr;
}
inline int esp_partition_register_external(
    esp_flash_t *, size_t, size_t, const char *, int, int subtype, const esp_partition_t **out
) {
	mock.sequence += "register ";
	mock.partition.subtype = subtype;
	*out = &mock.partition;
	return 0;
}
inline int esp_partition_deregister_external(const esp_partition_t *) {
	mock.sequence += "deregister ";
	return 0;
}
inline int esp_partition_read(const esp_partition_t *p, size_t offset, void *out, size_t length) {
	assert(p == &mock.partition && offset + length <= mock.data.size());
	if (mock.readError) return mock.readError;
	mock.bytesRead += length;
	std::memcpy(out, mock.data.data() + offset, length);
	return 0;
}
inline bool esp_littlefs_partition_mounted(const esp_partition_t *p) {
	assert(p == &mock.partition);
	return mock.mounted;
}
inline int esp_vfs_littlefs_register(const esp_vfs_littlefs_conf_t *c) {
	assert(c->partition == &mock.partition && !c->partition_label);
	mock.sequence += "lfs ";
	mock.allowFormat = c->format_if_mount_failed;
	mock.mounted = !mock.mountError;
	return mock.mountError;
}
inline int esp_littlefs_partition_info(const esp_partition_t *p, size_t *total, size_t *used) {
	assert(esp_littlefs_partition_mounted(p));
	*total = 65536;
	*used = 8192;
	return mock.infoError;
}
inline int esp_littlefs_format_partition(const esp_partition_t *p) {
	assert(esp_littlefs_partition_mounted(p));
	mock.sequence += "reset-lfs ";
	mock.mounted = mock.remount;
	return mock.formatError;
}
inline int esp_vfs_littlefs_unregister_partition(const esp_partition_t *p) {
	assert(p == &mock.partition);
	mock.sequence += "unregister-lfs ";
	if (!mock.unmountError) mock.mounted = false;
	return mock.unmountError;
}
inline int esp_vfs_fat_spiflash_mount_rw_wl(
    const char *, const char *, const esp_vfs_fat_mount_config_t *c, wl_handle_t *wl
) {
	mock.sequence += "fat ";
	mock.allowFormat = c->format_if_mount_failed;
	mock.mounted = !mock.mountError;
	*wl = 7;
	return mock.mountError;
}
inline int esp_vfs_fat_info(const char *, uint64_t *total, uint64_t *free) {
	if (!mock.mounted) return ESP_ERR_INVALID_STATE;
	*total = 49152;
	*free = 40960;
	return mock.infoError;
}
inline int esp_vfs_fat_spiflash_format_cfg_rw_wl(const char *, const char *, esp_vfs_fat_mount_config_t *) {
	mock.sequence += "reset-fat ";
	mock.mounted = mock.remount;
	return mock.formatError;
}
inline int esp_vfs_fat_spiflash_unmount_rw_wl(const char *, wl_handle_t wl) {
	assert(mock.mounted && wl == 7);
	mock.sequence += "unregister-fat ";
	mock.mounted = false;
	return 0;
}
inline int wl_unmount(wl_handle_t wl) {
	assert(wl == 7);
	mock.sequence += "wl ";
	return 0;
}
int esp_vfs_fat_sdcard_format_cfg(const char *, sdmmc_card_t *, esp_vfs_fat_mount_config_t *);
