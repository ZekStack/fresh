#!/usr/bin/env python3
"""Exercise Fresh flash drivers against a simulated ESP-IDF partition and VFS."""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
HOST = ROOT / "test/host"
JSON = Path(os.environ.get("ARDUINOJSON_DIR", ROOT / ".ci/ArduinoJson/src"))


def main():
    if not (JSON / "ArduinoJson.h").is_file():
        raise SystemExit(f"Set ARDUINOJSON_DIR to ArduinoJson 7.4.3's src directory: {JSON}")
    with tempfile.TemporaryDirectory(prefix="fresh-flash-") as directory:
        work = Path(directory)
        (work / "driver").mkdir()
        for header in (
            "driver/gpio.h", "driver/spi_master.h", "esp_flash.h", "esp_partition.h",
            "esp_err.h", "esp_flash_spi_init.h", "esp_vfs_fat.h", "esp_littlefs.h",
            "spi_flash_mmap.h", "wear_levelling.h", "sdmmc_cmd.h", "sd_pwr_ctrl.h",
        ):
            (work / header).write_text('#include "fresh_flash_idf.h"\n')
        sources = [
            "Fresh.cpp", "FreshFormat.cpp", "FreshStorageAccess.cpp", "FreshStorageBackend.cpp",
            "FreshStorageRename.cpp", "FreshFile.cpp",
            "storage/FreshLittleFSStorage.cpp", "storage/FreshSPIFlashStorage.cpp",
        ]
        flags = [
            os.environ.get("CXX", "g++"), "-std=c++20", "-pthread", "-DESP32",
            "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
            "-DARDUINOJSON_ENABLE_ARDUINO_STRING=0", "-DARDUINOJSON_ENABLE_ARDUINO_STREAM=0",
            "-DARDUINOJSON_ENABLE_ARDUINO_PRINT=0", f"-I{work}", f"-I{HOST}",
            f"-I{HOST / 'fresh-platform'}", f"-I{ROOT / 'src'}", f"-I{JSON}",
        ]
        def compile_one(source, *options):
            output = work / (source.name + ".o")
            subprocess.run([*flags, *options, "-c", source, "-o", output], check=True)
            return output

        with ThreadPoolExecutor(max_workers=2) as pool:
            objects = list(pool.map(compile_one, (ROOT / "src" / s for s in sources)))
        for options in ([], ["-DCONFIG_LITTLEFS_MMAP_PARTITION=1"]):
            driver = compile_one(ROOT / "src/storage/FreshFlashStorage.cpp", *options)
            # Only the test translation unit can call Fresh's guarded mount/format hooks.
            test = compile_one(HOST / "fresh_flash_storage_test.cpp", "-fno-access-control", *options)
            binary = work / "flash"
            subprocess.run([*flags, *objects, driver, test, "-o", binary], check=True)
            subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
