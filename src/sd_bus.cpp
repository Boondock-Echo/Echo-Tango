#include "sd_bus.h"

#include <cerrno>
#include <cstring>
#include <cstdio>
#include <sys/stat.h>
#include <esp_attr.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <sdmmc_cmd.h>
#include <soc/soc_memory_types.h>

extern "C" esp_err_t __real_sdmmc_read_sectors(sdmmc_card_t *card, void *dst,
                                              size_t startSector, size_t sectorCount);
extern "C" esp_err_t __real_sdmmc_write_sectors(sdmmc_card_t *card, const void *src,
                                               size_t startSector, size_t sectorCount);

namespace
{
    // Reserve a DMA-capable sector buffer before the heap can fragment. Wrapping
    // the SDK sector calls covers FatFS metadata I/O as well as file payloads.
    DMA_ATTR uint8_t g_sdDmaSector[512];
    StaticSemaphore_t g_sdDmaMutexStorage;
    SemaphoreHandle_t g_sdDmaMutex = nullptr;

    bool useReservedSdSector(const sdmmc_card_t *card, const void *buffer, size_t sectorCount)
    {
        return g_sdDmaMutex != nullptr && card != nullptr && buffer != nullptr &&
               sectorCount != 0 && card->csd.sector_size > 0 &&
               static_cast<size_t>(card->csd.sector_size) <= sizeof(g_sdDmaSector) &&
               (!esp_ptr_dma_capable(buffer) || reinterpret_cast<uintptr_t>(buffer) % 4 != 0);
    }

    template<typename Byte, typename Transfer>
    esp_err_t transferWithReservedSdSector(sdmmc_card_t *card, Byte *buffer,
                                          size_t startSector, size_t sectorCount, Transfer transfer)
    {
        const size_t capacity = card->csd.capacity;
        if (startSector >= capacity || sectorCount > capacity - startSector)
        {
            return ESP_ERR_INVALID_SIZE;
        }
        if (xSemaphoreTake(g_sdDmaMutex, portMAX_DELAY) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }

        const size_t sectorSize = card->csd.sector_size;
        esp_err_t result = ESP_OK;
        for (size_t i = 0; i < sectorCount; ++i)
        {
            result = transfer(card, buffer, startSector + i, sectorSize);
            if (result != ESP_OK)
            {
                break;
            }
            buffer += sectorSize;
        }
        xSemaphoreGive(g_sdDmaMutex);
        return result;
    }
}

extern "C" esp_err_t __wrap_sdmmc_read_sectors(sdmmc_card_t *card, void *dst,
                                              size_t startSector, size_t sectorCount)
{
    if (!useReservedSdSector(card, dst, sectorCount))
    {
        return __real_sdmmc_read_sectors(card, dst, startSector, sectorCount);
    }
    return transferWithReservedSdSector(card, static_cast<uint8_t *>(dst), startSector, sectorCount,
        [](sdmmc_card_t *card, uint8_t *dst, size_t sector, size_t sectorSize) {
            const esp_err_t result = __real_sdmmc_read_sectors(card, g_sdDmaSector, sector, 1);
            if (result == ESP_OK)
            {
                std::memcpy(dst, g_sdDmaSector, sectorSize);
            }
            return result;
        });
}

extern "C" esp_err_t __wrap_sdmmc_write_sectors(sdmmc_card_t *card, const void *src,
                                               size_t startSector, size_t sectorCount)
{
    if (!useReservedSdSector(card, src, sectorCount))
    {
        return __real_sdmmc_write_sectors(card, src, startSector, sectorCount);
    }
    return transferWithReservedSdSector(card, static_cast<const uint8_t *>(src), startSector, sectorCount,
        [](sdmmc_card_t *card, const uint8_t *src, size_t sector, size_t sectorSize) {
            std::memcpy(g_sdDmaSector, src, sectorSize);
            return __real_sdmmc_write_sectors(card, g_sdDmaSector, sector, 1);
        });
}

namespace sd_bus
{
    namespace
    {
        SemaphoreHandle_t g_sdBusMutex = nullptr;
        char g_sdMountPoint[64] = {}; // Access only while holding the SD bus.

        void ensureMutex()
        {
            if (g_sdBusMutex != nullptr)
            {
                return;
            }
            g_sdBusMutex = xSemaphoreCreateRecursiveMutex();
        }

        bool takeRecursive(uint32_t timeoutMs)
        {
            ensureMutex();
            if (g_sdBusMutex == nullptr)
            {
                return false;
            }

            const TickType_t sliceTicks = pdMS_TO_TICKS(SD_BUS_LOCK_WAIT_SLICE_MS > 0 ? SD_BUS_LOCK_WAIT_SLICE_MS : 1);
            uint32_t waitedMs = 0;
            while (true)
            {
                if (xSemaphoreTakeRecursive(g_sdBusMutex, sliceTicks) == pdTRUE)
                {
                    return true;
                }
                (void)esp_task_wdt_reset();
                if (timeoutMs == 0)
                {
                    return false;
                }
                waitedMs += SD_BUS_LOCK_WAIT_SLICE_MS;
                if (waitedMs >= timeoutMs)
                {
                    return false;
                }
            }
        }
    } // namespace

    void init()
    {
        if (g_sdDmaMutex == nullptr)
        {
            g_sdDmaMutex = xSemaphoreCreateMutexStatic(&g_sdDmaMutexStorage);
        }
        ensureMutex();
    }

    bool lock(uint32_t timeoutMs)
    {
        return takeRecursive(timeoutMs);
    }

    void unlock()
    {
        if (g_sdBusMutex != nullptr)
        {
            xSemaphoreGiveRecursive(g_sdBusMutex);
        }
    }

    Guard::Guard(uint32_t timeoutMs)
        : locked_(takeRecursive(timeoutMs))
    {
    }

    Guard::~Guard()
    {
        if (locked_ && g_sdBusMutex != nullptr)
        {
            xSemaphoreGiveRecursive(g_sdBusMutex);
        }
    }

    SdFile::SdFile(File file)
        : file_(file)
    {
    }

    SdFile::SdFile(const SdFile &other)
        : file_(other.file_)
    {
    }

    SdFile &SdFile::operator=(const SdFile &other)
    {
        if (this != &other)
        {
            file_ = other.file_;
        }
        return *this;
    }

    SdFile &SdFile::operator=(File file)
    {
        file_ = file;
        return *this;
    }

    SdFile::operator bool() const
    {
        return static_cast<bool>(file_);
    }

    int SdFile::available()
    {
        Guard g;
        if (!g.locked() || !file_)
        {
            return 0;
        }
        return file_.available();
    }

    int SdFile::read()
    {
        Guard g;
        if (!g.locked() || !file_)
        {
            return -1;
        }
        return file_.read();
    }

    int SdFile::peek()
    {
        Guard g;
        if (!g.locked() || !file_)
        {
            return -1;
        }
        return file_.peek();
    }

    void SdFile::flush()
    {
        Guard g;
        if (!g.locked() || !file_)
        {
            return;
        }
        file_.flush();
    }

    size_t SdFile::write(uint8_t c)
    {
        Guard g;
        if (!g.locked() || !file_)
        {
            return 0;
        }
        return file_.write(c);
    }

    size_t SdFile::write(const uint8_t *buf, size_t size)
    {
        Guard g;
        if (!g.locked() || !file_)
        {
            return 0;
        }
        return file_.write(buf, size);
    }

    size_t SdFile::read(uint8_t *buf, size_t size)
    {
        Guard g;
        if (!g.locked() || !file_)
        {
            return 0;
        }
        return file_.read(buf, size);
    }

    ReadResult SdFile::readAt(uint32_t offset, uint8_t *buf, size_t size,
                              uint32_t lockTimeoutMs, const char *reopenPath)
    {
        Guard guard(lockTimeoutMs);
        if (!guard.locked())
            return {ReadStatus::LockTimeout, 0, 0};
        if (reopenPath != nullptr)
        {
            // A fresh file handle clears any latched filesystem error.
            file_.close();
            errno = 0;
            file_ = SD_MMC.open(reopenPath, FILE_READ);
            if (!file_)
                return {ReadStatus::OpenFailed, 0, errno};
        }
        if (!file_)
            return {ReadStatus::InvalidFile, 0, 0};

        if (file_.position() != offset)
        {
            errno = 0;
            if (!file_.seek(offset))
                return {ReadStatus::SeekFailed, 0, errno};
        }

        errno = 0;
        const size_t bytes = file_.read(buf, size);
        if (bytes == 0)
            return {ReadStatus::NoData, 0, errno};
        return {ReadStatus::Ok, bytes, 0};
    }

    bool SdFile::seek(uint32_t pos)
    {
        Guard g;
        if (!g.locked() || !file_)
        {
            return false;
        }
        return file_.seek(pos);
    }

    void SdFile::close()
    {
        Guard g;
        if (!g.locked() || !file_)
        {
            return;
        }
        file_.close();
    }

    size_t SdFile::size()
    {
        Guard g;
        if (!g.locked() || !file_)
        {
            return 0;
        }
        return file_.size();
    }

    bool SdFile::isDirectory()
    {
        Guard g;
        if (!g.locked() || !file_)
        {
            return false;
        }
        return file_.isDirectory();
    }

    const char *SdFile::name()
    {
        Guard g;
        if (!g.locked() || !file_)
        {
            return "";
        }
        return file_.name();
    }

    SdFile SdFile::openNextFile(const char *mode)
    {
        Guard g;
        if (!g.locked() || !file_)
        {
            return SdFile();
        }
        return SdFile(file_.openNextFile(mode));
    }

    PathStatus pathStatus(const char *path)
    {
        Guard g;
        if (!g.locked() || !path || path[0] != '/' || !g_sdMountPoint[0] ||
            SD_MMC.cardType() == CARD_NONE)
            return PathStatus::Error;

        char fullPath[192];
        const int n = std::snprintf(fullPath, sizeof(fullPath), "%s%s", g_sdMountPoint, path);
        if (n <= 0 || size_t(n) >= sizeof(fullPath))
            return PathStatus::Error;
        struct stat info = {};
        errno = 0;
        if (::stat(fullPath, &info) == 0)
            return PathStatus::Present;
        return errno == ENOENT ? PathStatus::Missing : PathStatus::Error;
    }

    bool exists(const char *path)
    {
        Guard g;
        if (!g.locked() || path == nullptr)
        {
            return false;
        }
        return SD_MMC.exists(path);
    }

    bool exists(const String &path)
    {
        return exists(path.c_str());
    }

    bool mkdir(const char *path)
    {
        Guard g;
        if (!g.locked() || path == nullptr)
        {
            return false;
        }
        return SD_MMC.mkdir(path);
    }

    bool mkdir(const String &path)
    {
        return mkdir(path.c_str());
    }

    bool rename(const char *pathFrom, const char *pathTo)
    {
        Guard g;
        if (!g.locked() || pathFrom == nullptr || pathTo == nullptr)
        {
            return false;
        }
        return SD_MMC.rename(pathFrom, pathTo);
    }

    bool rename(const String &pathFrom, const String &pathTo)
    {
        return rename(pathFrom.c_str(), pathTo.c_str());
    }

    bool remove(const char *path)
    {
        Guard g;
        if (!g.locked() || path == nullptr)
        {
            return false;
        }
        return SD_MMC.remove(path);
    }

    bool remove(const String &path)
    {
        return remove(path.c_str());
    }

    bool rmdir(const char *path)
    {
        Guard g;
        if (!g.locked() || path == nullptr)
        {
            return false;
        }
        return SD_MMC.rmdir(path);
    }

    bool rmdir(const String &path)
    {
        return rmdir(path.c_str());
    }

    SdFile open(const char *path, const char *mode)
    {
        Guard g;
        if (!g.locked() || path == nullptr)
        {
            return SdFile();
        }
        return SdFile(SD_MMC.open(path, mode));
    }

    SdFile open(const String &path, const char *mode)
    {
        return open(path.c_str(), mode);
    }

    uint8_t cardType()
    {
        Guard g;
        if (!g.locked())
        {
            return CARD_NONE;
        }
        return SD_MMC.cardType();
    }

    uint64_t totalBytes()
    {
        Guard g;
        if (!g.locked())
        {
            return 0;
        }
        return SD_MMC.totalBytes();
    }

    uint64_t usedBytes()
    {
        Guard g;
        if (!g.locked())
        {
            return 0;
        }
        return SD_MMC.usedBytes();
    }

    bool mount(const char *mountpoint, bool mode1bit, bool formatIfMountFailed, uint32_t frequency, uint8_t maxOpenFiles)
    {
        Guard g(SD_BUS_MOUNT_LOCK_TIMEOUT_MS);
        if (!g.locked())
        {
            return false;
        }
        if (!mountpoint || strlen(mountpoint) >= sizeof(g_sdMountPoint))
            return false;
        const bool mounted = SD_MMC.begin(mountpoint, mode1bit, formatIfMountFailed, frequency, maxOpenFiles);
        if (mounted)
            std::strcpy(g_sdMountPoint, mountpoint);
        else
            g_sdMountPoint[0] = '\0';
        return mounted;
    }

    void unmount()
    {
        Guard g(SD_BUS_MOUNT_LOCK_TIMEOUT_MS);
        if (!g.locked())
        {
            return;
        }
        SD_MMC.end();
        g_sdMountPoint[0] = '\0';
    }

}
