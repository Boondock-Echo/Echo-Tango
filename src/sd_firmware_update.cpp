#include "sd_firmware_update.h"

#include <Arduino.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <esp_task_wdt.h>
#include <cstdio>

#include "config.h"
#include "logger.h"
#include "sd_bus.h"

namespace {
constexpr const char* kFirmwarePath = "/firmware/firmware.bin";

// Stage the file under the target partition's name before activating the image.
// Only that partition's newly running firmware can finish naming the archive.
void pendingPath(const esp_partition_t* partition, char (&path)[64])
{
    std::snprintf(path, sizeof(path), "/firmware/firmware.pending.%s", partition->label);
}

bool renameReplacing(const char* from, const char* to)
{
    const auto status = sd_bus::pathStatus(to);
    if (status == sd_bus::PathStatus::Error)
        return false;
    if (status == sd_bus::PathStatus::Present && !sd_bus::remove(to))
        return false;
    return sd_bus::rename(from, to);
}

void archiveRunningFirmware()
{
    const auto* running = esp_ota_get_running_partition();
    if (!running)
        return;

    char pending[64];
    pendingPath(running, pending);
    if (sd_bus::pathStatus(pending) != sd_bus::PathStatus::Present)
        return;

    // FIRMWARE is FIRMWARE_PREFIX followed by '-' and the version string.
    const char* firmware = FIRMWARE;
    char archive[96];
    std::snprintf(archive, sizeof(archive), "/firmware/firmware.%s.%s",
                  FIRMWARE_PREFIX, firmware + sizeof(FIRMWARE_PREFIX));
    if (renameReplacing(pending, archive))
        logInfof("[Firmware] SD update archived as %s", archive);
    else
        logWarnf("[Firmware] Could not rename %s to %s", pending, archive);
}
} // namespace

void sdFirmwareUpdateAtBoot()
{
    archiveRunningFirmware();

    const auto status = sd_bus::pathStatus(kFirmwarePath);
    if (status == sd_bus::PathStatus::Missing)
        return;
    if (status != sd_bus::PathStatus::Present)
    {
        logWarnf("[Firmware] Could not check SD firmware file");
        return;
    }

    auto file = sd_bus::open(kFirmwarePath, FILE_READ);
    if (!file || file.isDirectory())
    {
        file.close();
        logWarnf("[Firmware] Could not open %s", kFirmwarePath);
        return;
    }

    const size_t size = file.size();
    const auto* target = esp_ota_get_next_update_partition(nullptr);
    if (!target || size == 0 || !Update.begin(size))
    {
        file.close();
        logErrorf("[Firmware] Could not begin SD firmware update");
        return;
    }

    logInfof("[Firmware] Flashing %s (%u bytes)", kFirmwarePath,
             static_cast<unsigned>(size));
    uint8_t buffer[1024];
    size_t written = 0;
    while (written < size)
    {
        const size_t remaining = size - written;
        const size_t count = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
        const size_t bytes = file.read(buffer, count);
        if (bytes != count || Update.write(buffer, bytes) != bytes)
            break;
        written += bytes;
        if (esp_task_wdt_status(nullptr) == ESP_OK)
            esp_task_wdt_reset();
        delay(1);
    }
    file.close();

    if (written != size)
    {
        Update.abort();
        logErrorf("[Firmware] SD firmware read/write failed after %u of %u bytes",
                  static_cast<unsigned>(written), static_cast<unsigned>(size));
        return;
    }

    // Remove the trigger before Update.end() selects the new boot partition.
    // If renaming fails, leave the current boot partition unchanged.
    char pending[64];
    pendingPath(target, pending);
    if (!renameReplacing(kFirmwarePath, pending))
    {
        Update.abort();
        logErrorf("[Firmware] Could not stage SD firmware file; update aborted");
        return;
    }

    if (!Update.end() || !Update.isFinished())
    {
        Update.abort();
        if (!sd_bus::rename(pending, kFirmwarePath))
            logErrorf("[Firmware] Could not restore %s; image remains at %s",
                      kFirmwarePath, pending);
        logErrorf("[Firmware] SD firmware update failed");
        return;
    }

    logInfof("[Firmware] SD firmware update successful; rebooting");
    logger_flush();
    ESP.restart();
}
