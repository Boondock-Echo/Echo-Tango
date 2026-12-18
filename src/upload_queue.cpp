#include "upload_queue.h"
#include "network.h"
#include "networkHandller.h"
#include "logger.h"
#include "common.h"
#include "timekeeper.h"
#include "recorder.h"
#include "sd_bus.h"
#include <ArduinoJson.h>
#include <esp_task_wdt.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>

// Mutex timeout for queue/pool operations (upload task backs off so recorder is not disrupted)
static constexpr uint32_t kQueueMutexTimeoutMs = 300;

// Brief /pending locks for directory scans (do not hold mutex across full-tree walk)
static constexpr uint32_t kPendingScanLockMs = 400;
static constexpr int kPendingScanLockAttempts = 3;

// Recorder rename and markUploaded share longer lock attempts
static constexpr uint32_t kPendingRenameLockMs = 3000;
static constexpr int kPendingRenameLockAttempts = 3;
static constexpr uint32_t kPendingRenameRetryDelayMs = 100;

// In-memory pending count. Loaded once at startup, then updated with upload-list changes.
static std::atomic<size_t> g_pendingUploadCount{0};

// Byte position of the next fallback appended by RecordTask in this boot.
// Never infer boot identity from a filename or a plausible uptime.
static constexpr uint32_t kNoOffset = UINT32_MAX;
static constexpr char kFallbackDir[] = "/pending/1970/01/01";
static std::atomic<uint32_t> g_clockOffset{kNoOffset};
static std::atomic<bool> g_psramNeedsClock{false};

static void decrementPendingUploadCount(size_t amount)
{
    size_t count = g_pendingUploadCount.load(std::memory_order_relaxed);
    while (count > 0 &&
           !g_pendingUploadCount.compare_exchange_weak(count, count > amount ? count - amount : 0,
                                                       std::memory_order_relaxed))
    {
    }
}

// Startup recovery only; never scan the filesystem from an HTTP status request.
static void scanPendingCountListLines(const String& dirPath, size_t& count, uint32_t& iterationCount);

static constexpr int kReleaseRetryCount = 3;
static constexpr uint32_t kReleaseRetryDelayMs = 10;

// PSRAM queue for recordings when SD card is unavailable
namespace {
    PsramQueueEntry g_psramQueue[kPsramQueueMaxEntries];
    bool g_psramQueueInitialized = false;

    // PSRAM buffer pool (7 buffers of 480044 bytes each)
    uint8_t *g_psramPoolBuffers[kPsramPoolSize] = {nullptr};
    bool g_psramPoolInUse[kPsramPoolSize] = {false};
    bool g_psramPoolInitialized = false;
    static std::atomic<PsramQueueEntry *> g_entryInUpload{nullptr}; // skip this entry in dropOldestEntry
}

// Mutexes for recorder/upload task synchronization (created in *_begin, never exposed)
static SemaphoreHandle_t g_psramMutex = nullptr;
// Mutex for /pending directory access (scan vs create/rename)
static SemaphoreHandle_t g_pendingDirMutex = nullptr;

// Return buffer to pool without taking mutex (call only while holding g_psramMutex)
static void psramPool_return_unlocked(uint8_t* ptr)
{
    if (ptr == nullptr || !g_psramPoolInitialized)
    {
        return;
    }
    for (size_t i = 0; i < kPsramPoolSize; ++i)
    {
        if (g_psramPoolBuffers[i] == ptr)
        {
            g_psramPoolInUse[i] = false;
            return;
        }
    }
}

bool psramPool_begin()
{
    if (g_psramPoolInitialized)
    {
        return true;
    }
    for (size_t i = 0; i < kPsramPoolSize; ++i)
    {
        g_psramPoolBuffers[i] = static_cast<uint8_t *>(heap_caps_malloc(kPsramPoolBufferSize, MALLOC_CAP_SPIRAM));
        if (g_psramPoolBuffers[i] == nullptr)
        {
            while (i > 0)
            {
                heap_caps_free(g_psramPoolBuffers[--i]);
                g_psramPoolBuffers[i] = nullptr;
            }
            return false;
        }
        g_psramPoolInUse[i] = false;
    }
    g_psramPoolInitialized = true;
    return true;
}

uint8_t *psramPool_take()
{
    if (!g_psramPoolInitialized || g_psramMutex == nullptr)
    {
        return nullptr;
    }
    if (xSemaphoreTake(g_psramMutex, pdMS_TO_TICKS(kQueueMutexTimeoutMs)) != pdTRUE)
    {
        return nullptr;
    }
    uint8_t* result = nullptr;
    for (size_t i = 0; i < kPsramPoolSize; ++i)
    {
        if (!g_psramPoolInUse[i])
        {
            g_psramPoolInUse[i] = true;
            result = g_psramPoolBuffers[i];
            break;
        }
    }
    xSemaphoreGive(g_psramMutex);
    return result;
}

void psramPool_return(uint8_t *ptr)
{
    if (ptr == nullptr || !g_psramPoolInitialized || g_psramMutex == nullptr)
    {
        return;
    }
    if (xSemaphoreTake(g_psramMutex, pdMS_TO_TICKS(kQueueMutexTimeoutMs)) != pdTRUE)
    {
        return;
    }
    psramPool_return_unlocked(ptr);
    xSemaphoreGive(g_psramMutex);
}

bool psramQueue_begin() {
    if (g_psramQueueInitialized) {
        return true;
    }

    if (g_psramMutex == nullptr) {
        g_psramMutex = xSemaphoreCreateMutex();
        if (g_psramMutex == nullptr) {
            return false;
        }
    }

    if (!psramPool_begin()){
        return false;
    }

    // Initialize all queue entries
    for (size_t i = 0; i < kPsramQueueMaxEntries; ++i) {
        g_psramQueue[i].data = nullptr;
        g_psramQueue[i].dataSize = 0;
        g_psramQueue[i].durationMs = 0;
        g_psramQueue[i].peakDb = -120.0f;
        g_psramQueue[i].recordedAtEpoch = 0;
        g_psramQueue[i].recordedAtMs = 0;
        g_psramQueue[i].inUse = false;
        g_psramQueue[i].uploadRetryCount = 0;
    }
    
    g_psramQueueInitialized = true;
    return true;
}

bool psramQueue_addRecording(uint8_t* data, size_t dataSize, uint32_t durationMs, float peakDb, time_t recordedAtEpoch, uint64_t recordedAtMs, bool suffix) {
    if (!g_psramQueueInitialized) {
        psramQueue_begin();
    }
    if (g_psramMutex == nullptr) {
        return false;
    }
    if (xSemaphoreTake(g_psramMutex, pdMS_TO_TICKS(kQueueMutexTimeoutMs)) != pdTRUE) {
        return false;
    }
    bool added = false;
    for (size_t i = 0; i < kPsramQueueMaxEntries; ++i) {
        if (!g_psramQueue[i].inUse) {
            g_psramQueue[i].data = data;
            g_psramQueue[i].dataSize = dataSize;
            g_psramQueue[i].durationMs = durationMs;
            g_psramQueue[i].peakDb = peakDb;
            g_psramQueue[i].recordedAtEpoch = recordedAtEpoch;
            g_psramQueue[i].recordedAtMs = recordedAtMs;
            g_psramQueue[i].suffix = suffix;
            if (!isEpochValid(recordedAtEpoch)) g_psramNeedsClock = true;
            g_psramQueue[i].inUse = true;
            g_psramQueue[i].uploadRetryCount = 0;
            added = true;
            break;
        }
    }
    xSemaphoreGive(g_psramMutex);
    if (!added) {
        logWarnf("[PsramQueue] Queue full, cannot add recording");
    }
    return added;
}

PsramQueueEntry* psramQueue_getNextEntry() {
    if (!g_psramQueueInitialized || g_psramMutex == nullptr) {
        g_entryInUpload = nullptr;
        return nullptr;
    }
    if (xSemaphoreTake(g_psramMutex, pdMS_TO_TICKS(kQueueMutexTimeoutMs)) != pdTRUE) {
        return nullptr;
    }
    PsramQueueEntry* oldest = nullptr;
    uint64_t oldestMs = 0;
    for (size_t i = 0; i < kPsramQueueMaxEntries; ++i) {
        if (g_psramQueue[i].inUse && g_psramQueue[i].data != nullptr) {
            if (!isEpochValid(g_psramQueue[i].recordedAtEpoch)) continue;
            if (oldest == nullptr || g_psramQueue[i].recordedAtMs < oldestMs) {
                oldest = &g_psramQueue[i];
                oldestMs = g_psramQueue[i].recordedAtMs;
            }
        }
    }
    g_entryInUpload = oldest;
    xSemaphoreGive(g_psramMutex);
    return oldest;
}

void psramQueue_finishAttempt(PsramQueueEntry *entry)
{
    g_entryInUpload.compare_exchange_strong(entry, nullptr);
}

void psramQueue_releaseEntry(PsramQueueEntry* entry) {
    if (entry == nullptr || g_psramMutex == nullptr) {
        return;
    }
    for (int retry = 0; retry < kReleaseRetryCount; ++retry) {
        if (xSemaphoreTake(g_psramMutex, pdMS_TO_TICKS(kQueueMutexTimeoutMs)) == pdTRUE) {
            if (g_entryInUpload == entry) {
                g_entryInUpload = nullptr;
            }
            if (entry->data != nullptr) {
                psramPool_return_unlocked(entry->data);
                entry->data = nullptr;
            }
            entry->dataSize = 0;
            entry->durationMs = 0;
            entry->peakDb = -120.0f;
            entry->recordedAtEpoch = 0;
            entry->recordedAtMs = 0;
            entry->inUse = false;
            entry->uploadRetryCount = 0;
            xSemaphoreGive(g_psramMutex);
            return;
        }
        if (retry < kReleaseRetryCount - 1) {
            vTaskDelay(pdMS_TO_TICKS(kReleaseRetryDelayMs));
        }
    }
    logErrorf("[PsramQueue] releaseEntry mutex timeout, slot may be stuck until reboot");
}

void psramQueue_dropOldestEntry() {
    if (!g_psramQueueInitialized || g_psramMutex == nullptr) {
        return;
    }
    if (xSemaphoreTake(g_psramMutex, pdMS_TO_TICKS(kQueueMutexTimeoutMs)) != pdTRUE) {
        return;
    }
    PsramQueueEntry *oldest = nullptr;
    uint64_t oldestMs = 0;
    for (size_t i = 0; i < kPsramQueueMaxEntries; ++i) {
        if (!g_psramQueue[i].inUse || g_psramQueue[i].data == nullptr) {
            continue;
        }
        if (&g_psramQueue[i] == g_entryInUpload) {
            continue;
        }
        if (oldest == nullptr || g_psramQueue[i].recordedAtMs < oldestMs) {
            oldest = &g_psramQueue[i];
            oldestMs = g_psramQueue[i].recordedAtMs;
        }
    }
    if (oldest == nullptr) {
        xSemaphoreGive(g_psramMutex);
        return;
    }
    // Server unreachable or upload stalled: dropping is expected backpressure, not a system-fatal condition.
    {
        static unsigned long s_lastPsramDropLogMs = 0;
        constexpr unsigned long kPsramDropLogMinIntervalMs = 30000;
        const unsigned long now = millis();
        if (s_lastPsramDropLogMs == 0 || (now - s_lastPsramDropLogMs) >= kPsramDropLogMinIntervalMs)
        {
            s_lastPsramDropLogMs = now;
            logErrorf("[PsramQueue] Dropping oldest recording (queue full; uploads not draining — check network/server)");
        }
    }
    if (oldest->data != nullptr) {
        psramPool_return_unlocked(oldest->data);
        oldest->data = nullptr;
    }
    oldest->dataSize = 0;
    oldest->durationMs = 0;
    oldest->peakDb = -120.0f;
    oldest->recordedAtEpoch = 0;
    oldest->recordedAtMs = 0;
    oldest->inUse = false;
    oldest->uploadRetryCount = 0;
    xSemaphoreGive(g_psramMutex);
}

size_t psramQueue_getPendingCount() {
    if (!g_psramQueueInitialized || g_psramMutex == nullptr) {
        return 0;
    }
    if (xSemaphoreTake(g_psramMutex, pdMS_TO_TICKS(kQueueMutexTimeoutMs)) != pdTRUE) {
        return 0;
    }
    size_t count = 0;
    for (size_t i = 0; i < kPsramQueueMaxEntries; ++i) {
        if (g_psramQueue[i].inUse) {
            count++;
        }
    }
    xSemaphoreGive(g_psramMutex);
    return count;
}

size_t psramQueue_getAvailableSlots() {
    if (!g_psramQueueInitialized || g_psramMutex == nullptr) {
        return kPsramQueueMaxEntries;
    }
    if (xSemaphoreTake(g_psramMutex, pdMS_TO_TICKS(kQueueMutexTimeoutMs)) != pdTRUE) {
        return 0;
    }
    size_t count = 0;
    for (size_t i = 0; i < kPsramQueueMaxEntries; ++i) {
        if (g_psramQueue[i].inUse) {
            count++;
        }
    }
    size_t available = kPsramQueueMaxEntries - count;
    xSemaphoreGive(g_psramMutex);
    return available;
}

bool uploadQueue_lockPendingDir(uint32_t timeoutMs) {
    if (g_pendingDirMutex == nullptr) {
        return true; // not yet initialized, single-threaded
    }
    return (xSemaphoreTake(g_pendingDirMutex, pdMS_TO_TICKS(timeoutMs)) == pdTRUE);
}

void uploadQueue_unlockPendingDir() {
    if (g_pendingDirMutex != nullptr) {
        xSemaphoreGive(g_pendingDirMutex);
    }
}

bool uploadQueue_begin() {
    // Only create /pending, /trash, and mutex when SD card is the active storage
    // (no SD card, disabled, init failed, or PSRAM recording mode → skip directory creation)
    if (!isStorageModeSdCard()) {
        return true;
    }
    if (g_pendingDirMutex == nullptr) {
        g_pendingDirMutex = xSemaphoreCreateMutex();
        if (g_pendingDirMutex == nullptr) {
            return false;
        }
    }
    // Create /pending directory if it doesn't exist
    if (!sd_bus::exists(kPendingDir)) {
        if (!sd_bus::mkdir(kPendingDir)) {
            logErrorf("[UploadQueue] Failed to create %s directory\n", kPendingDir);
            return false;
        }
    }
    // Create /trash directory if it doesn't exist
    if (!sd_bus::exists(kTrashDir)) {
        if (!sd_bus::mkdir(kTrashDir)) {
            logErrorf("[UploadQueue] Failed to create %s directory\n", kTrashDir);
            return false;
        }
    }

    // Recover the pending count from persistent upload lists once per boot.
    // Normal additions/removals update the atomic counter without rescanning.
    size_t pendingCount = 0;
    uint32_t iterationCount = 0;
    scanPendingCountListLines(String(kPendingDir), pendingCount, iterationCount);
    g_pendingUploadCount.store(pendingCount, std::memory_order_release);
    return true;
}

// Pending layout: /pending/YYYY/MM/DD/YYYY-MM-DD-HH-MM-SS.{tmp,wav} (same hierarchy as inbox)
static String joinPendingPath(const String& base, const String& nameIn)
{
    const String name = nameIn;
    if (name.length() == 0)
    {
        return base;
    }
    if (name.startsWith("/"))
    {
        return name;
    }
    if (base.endsWith("/"))
    {
        return base + name;
    }
    return base + "/" + name;
}

static String basenameOnly(const String& nameStr)
{
    const int lastSlash = nameStr.lastIndexOf('/');
    if (lastSlash >= 0)
    {
        return nameStr.substring(lastSlash + 1);
    }
    return nameStr;
}

static bool lockPendingDirScanAttempt()
{
    for (int attempt = 0; attempt < kPendingScanLockAttempts; ++attempt)
    {
        if (uploadQueue_lockPendingDir(kPendingScanLockMs))
        {
            return true;
        }
        if (attempt + 1 < kPendingScanLockAttempts)
        {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    return false;
}

static bool lockPendingDirRenameAttempt()
{
    for (int attempt = 0; attempt < kPendingRenameLockAttempts; ++attempt)
    {
        if (uploadQueue_lockPendingDir(kPendingRenameLockMs))
        {
            return true;
        }
        if (attempt + 1 < kPendingRenameLockAttempts)
        {
            vTaskDelay(pdMS_TO_TICKS(kPendingRenameRetryDelayMs));
        }
    }
    return false;
}

// Do not walk /pending while an upload is already in progress (same task can nest; health must not).
// Recording is allowed: pickNextFromDayList only returns existing .wav names, never the open .tmp.
static bool shouldDeferPendingFilesystemScan()
{
    return networkHandler_isUploading();
}

static bool shouldDeferTempFileCleanup()
{
    return recorder_isRecording() || networkHandler_isUploading();
}

static void copyBasenameFromFullPath(const char* fullPath, char* out, size_t outLen)
{
    if (fullPath == nullptr || out == nullptr || outLen == 0)
    {
        return;
    }
    const char* slash = strrchr(fullPath, '/');
    const char* base = slash ? slash + 1 : fullPath;
    strncpy(out, base, outLen - 1);
    out[outLen - 1] = '\0';
}

static bool dayDirFromPendingWavPath(const char* pathOrName, char* dayDir, size_t dayDirLen)
{
    if (pathOrName == nullptr || dayDir == nullptr || dayDirLen < 24)
    {
        return false;
    }
    const char* slash = strrchr(pathOrName, '/');
    const char* base = slash ? slash + 1 : pathOrName;
    int y = 0, mo = 0, d = 0, hh = 0, mm = 0, ss = 0;
    unsigned long sfx = 0;
    if (std::sscanf(base, "%d-%d-%d-%d-%d-%d_%lu.wav", &y, &mo, &d, &hh, &mm, &ss, &sfx) != 7 &&
        std::sscanf(base, "%d-%d-%d-%d-%d-%d.wav", &y, &mo, &d, &hh, &mm, &ss) != 6)
    {
        return false;
    }
    std::snprintf(dayDir, dayDirLen, "/pending/%04d/%02d/%02d", y, mo, d);
    return true;
}

static bool listPathForPendingWav(const char* pathOrName, char* listPath, size_t listPathLen)
{
    char dayDir[40];
    if (!dayDirFromPendingWavPath(pathOrName, dayDir, sizeof(dayDir)))
    {
        return false;
    }
    std::snprintf(listPath, listPathLen, "%s/%s", dayDir, kUploadListFileName);
    return true;
}

static bool pendingFullPathFromBasename(const char* basename, char* out, size_t outLen)
{
    char dayDir[40];
    if (basename == nullptr || out == nullptr || !dayDirFromPendingWavPath(basename, dayDir, sizeof(dayDir)))
    {
        return false;
    }
    std::snprintf(out, outLen, "%s/%s", dayDir, basename);
    return true;
}

// Read a bounded row in one SD read, rather than locking twice per byte.
// The explicit byte position also allows callers to resume after a reboot.
static bool readLineFromSd(sd_bus::SdFile& file, char* buf, size_t bufLen, uint32_t* offset)
{
    if (!buf || !offset || bufLen < 2 || !file.seek(*offset))
        return false;

    const size_t n = file.read(reinterpret_cast<uint8_t*>(buf), bufLen);
    if (!n || n > bufLen)
        return false;
    char* end = static_cast<char*>(memchr(buf, '\n', n));
    if (!end)
        return false; // Do not consume a partial or malformed row.
    const size_t consumed = end - buf + 1;
    if (consumed > UINT32_MAX - *offset)
        return false;
    *offset += consumed;
    if (end > buf && end[-1] == '\r')
        --end;
    *end = '\0';
    return true;
}

static void trimUploadListRow(char* s)
{
    if (s == nullptr)
    {
        return;
    }
    char* start = s;
    while (*start == ' ' || *start == '\t')
    {
        ++start;
    }
    // A comment tracks a local-only WAV awaiting sync. It must never
    // become an upload or count toward the queue, even after a reboot.
    // A ! prefix is a completed row; its length is kept unchanged.
    if (*start == '#' || *start == '!')
    {
        *s = 0;
        return;
    }
    if (start != s)
    {
        memmove(s, start, strlen(start) + 1);
    }
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t'))
    {
        s[--len] = '\0';
    }
}

static bool uploadList_appendBasename(const char* listPath, const char* basename,
                                      uint32_t* rowOffset = nullptr, bool fallback = false)
{
    if (listPath == nullptr || basename == nullptr || basename[0] == '\0')
    {
        return false;
    }
    sd_bus::SdFile listFile = sd_bus::open(listPath, FILE_APPEND);
    if (!listFile)
    {
        logErrorf("[UploadList] Failed to append %s to %s\n", basename, listPath);
        return false;
    }
    const bool first = fallback && g_clockOffset == kNoOffset;
    // A newly created ESP32 VFS file may not have a cached stat until a
    // write is flushed. Compute the row start from its committed end.
    if (first) g_clockOffset = 0;
    const size_t written = listFile.println(basename);
    bool complete = written == strlen(basename) + 2; // CRLF
    if (complete && (first || rowOffset))
    {
        listFile.flush();
        const size_t end = listFile.size();
        complete = end >= written;
        if (complete && rowOffset) *rowOffset = end - written;
        if (complete && first) g_clockOffset = end - written;
    }
    listFile.close();
    if (first && !complete) g_clockOffset = kNoOffset;
    return complete;
}

static bool uploadList_writeIndex(const char* dayDir, uint32_t offset);

// B1 stores a byte offset and its complement. A torn or invalid cursor
// falls back to scanning from zero. Untagged indexes are legacy line counts.
static uint32_t uploadList_readIndex(const char* dayDir, sd_bus::SdFile& listFile,
                                     bool migrate = false)
{
    char idxPath[64];
    std::snprintf(idxPath, sizeof(idxPath), "%s/%s", dayDir, kUploadListIndexFileName);
    auto idxFile = sd_bus::open(idxPath, FILE_READ);
    if (!idxFile)
        return 0;

    char buf[40];
    uint32_t idxOffset = 0;
    const bool read = readLineFromSd(idxFile, buf, sizeof(buf), &idxOffset);
    idxFile.close();
    if (!read)
        return 0;

    unsigned long value = 0, inverse = 0;
    int consumed = 0;
    if (sscanf(buf, "B1:%lu:%lu%n", &value, &inverse, &consumed) == 2 &&
        buf[consumed] == '\0' && value <= UINT32_MAX && inverse <= UINT32_MAX &&
        (uint32_t(value) ^ uint32_t(inverse)) == UINT32_MAX)
    {
        if (value == 0)
            return 0;
        uint8_t previous = 0;
        if (value <= listFile.size() && listFile.seek(value - 1) &&
            listFile.read(&previous, 1) == 1 && previous == '\n')
            return uint32_t(value);
        return 0;
    }

    // Preserve the existing logical cursor. Startup persists the conversion;
    // if that write fails, the next head completion will try again.
    consumed = 0;
    if (buf[0] < '0' || buf[0] > '9' ||
        sscanf(buf, "%lu%n", &value, &consumed) != 1 ||
        buf[consumed] != '\0' || value > UINT32_MAX)
        return 0;
    uint32_t offset = 0;
    char line[80];
    for (unsigned long i = 0; i < value; ++i)
    {
        if (!readLineFromSd(listFile, line, sizeof(line), &offset))
            return 0;
        if ((i & 31U) == 31U)
        {
            esp_task_wdt_reset();
            vTaskDelay(1);
        }
    }
    if (migrate && !uploadList_writeIndex(dayDir, offset))
        logWarnf("[UploadList] Legacy cursor migration deferred for %s", dayDir);
    return offset;
}

static bool uploadList_writeIndex(const char* dayDir, uint32_t offset)
{
    char idxPath[64];
    std::snprintf(idxPath, sizeof(idxPath), "%s/%s", dayDir, kUploadListIndexFileName);
    auto idxFile = sd_bus::open(idxPath, FILE_WRITE);
    if (!idxFile)
        return false;
    char buf[40];
    const int n = std::snprintf(buf, sizeof(buf), "B1:%lu:%lu\n",
                                static_cast<unsigned long>(offset),
                                static_cast<unsigned long>(offset ^ UINT32_MAX));
    const bool ok = n > 0 && size_t(n) < sizeof(buf) &&
        idxFile.write(reinterpret_cast<const uint8_t*>(buf), size_t(n)) == size_t(n);
    idxFile.flush();
    idxFile.close();
    return ok;
}

// Mark just the completed row in place. Unlike advancing a line-number
// cursor, this cannot retire a valid earlier recording skipped for retry.
// Preserve all offsets, including the current-boot clock recovery offset.
static bool uploadList_markCompleted(const char* listPath, uint32_t rowOffset)
{
    auto file = sd_bus::open(listPath, "r+");
    if (!file)
        return false;
    const bool ok = file.seek(rowOffset) && file.write(uint8_t('!')) == 1;
    file.flush();
    file.close();
    if (!ok)
        return false;
    auto verify = sd_bus::open(listPath, FILE_READ);
    uint8_t marker = 0;
    const bool verified = verify && verify.seek(rowOffset) &&
        verify.read(&marker, 1) == 1 && marker == '!';
    verify.close();
    return verified;
}

static bool uploadList_advancePastBasename(const char* dayDir, const char* basename)
{
    if (!dayDir || !*dayDir || !basename || !*basename)
        return false;
    char listPath[64];
    std::snprintf(listPath, sizeof(listPath), "%s/%s", dayDir, kUploadListFileName);
    auto listFile = sd_bus::open(listPath, FILE_READ);
    if (!listFile)
        return false;

    uint32_t offset = uploadList_readIndex(dayDir, listFile);
    bool earlierPending = false;
    uint32_t scanned = 0;
    char line[80];
    for (;;)
    {
        if (++scanned % 32 == 0)
            esp_task_wdt_reset();
        const uint32_t rowOffset = offset;
        if (!readLineFromSd(listFile, line, sizeof(line), &offset))
            break;
        trimUploadListRow(line);
        if (!line[0])
            continue;
        if (strcmp(line, basename) != 0)
        {
            earlierPending = true;
            continue;
        }
        listFile.close();
        if (!uploadList_markCompleted(listPath, rowOffset))
            return false;

        // The row marker is authoritative; a cursor-write failure only
        // causes extra scanning. Never advance beyond an earlier live row.
        if (!earlierPending && !uploadList_writeIndex(dayDir, offset))
            logWarnf("[UploadList] Could not persist byte cursor for %s", dayDir);
        decrementPendingUploadCount(1);
        return true;
    }
    listFile.close();
    return false;
}

static void uploadList_seedDayFromWavs(const char* dayDir)
{
    if (dayDir == nullptr || dayDir[0] == '\0')
    {
        return;
    }
    char listPath[64];
    std::snprintf(listPath, sizeof(listPath), "%s/%s", dayDir, kUploadListFileName);
    if (sd_bus::exists(listPath))
    {
        return;
    }

    sd_bus::SdFile dir = sd_bus::open(dayDir);
    if (!dir || !dir.isDirectory())
    {
        if (dir)
        {
            dir.close();
        }
        return;
    }

    bool wrote = false;
    size_t seededCount = 0;
    while (true)
    {
        sd_bus::SdFile entry = dir.openNextFile();
        if (!entry)
        {
            break;
        }
        const bool isDir = entry.isDirectory();
        const String nameStr = String(entry.name());
        entry.close();
        if (isDir || nameStr.length() == 0)
        {
            continue;
        }
        const String justName = basenameOnly(nameStr);
        if (justName.endsWith(".wav") && justName != kUploadListFileName && justName != kUploadListIndexFileName)
        {
            if (uploadList_appendBasename(listPath, justName.c_str()))
            {
                wrote = true;
                ++seededCount;
            }
        }
    }
    dir.close();
    if (wrote)
    {
        uploadList_writeIndex(dayDir, 0);
        g_pendingUploadCount.fetch_add(seededCount, std::memory_order_relaxed);
        logInfof("[UploadList] Seeded %s from existing .wav files", listPath);
    }
}

static void findNewestDayDir(const String& dirPath, String& newestDayDir, uint32_t& iterationCount,
                             const String& beforeDayDir = String())
{
    if (!lockPendingDirScanAttempt())
    {
        return;
    }
    sd_bus::SdFile dir = sd_bus::open(dirPath);
    uploadQueue_unlockPendingDir();
    if (!dir || !dir.isDirectory())
    {
        if (dir)
        {
            dir.close();
        }
        return;
    }

    bool sawChildDir = false;
    bool sawWav = false;
    bool sawList = false;
    while (true)
    {
        if (++iterationCount % 10 == 0)
        {
            esp_task_wdt_reset();
        }
        if (!lockPendingDirScanAttempt())
        {
            break;
        }
        sd_bus::SdFile entry = dir.openNextFile();
        uploadQueue_unlockPendingDir();
        if (!entry)
        {
            break;
        }
        const bool isDir = entry.isDirectory();
        const String nameStr = String(entry.name());
        entry.close();
        if (nameStr.length() == 0 || nameStr == "." || nameStr == "..")
        {
            continue;
        }
        const String fullPath = joinPendingPath(dirPath, nameStr);
        if (isDir)
        {
            sawChildDir = true;
            findNewestDayDir(fullPath, newestDayDir, iterationCount, beforeDayDir);
        }
        else
        {
            const String justName = basenameOnly(nameStr);
            if (justName == kUploadListFileName)
            {
                sawList = true;
            }
            else if (justName.endsWith(".wav"))
            {
                sawWav = true;
            }
        }
    }
    dir.close();

    if (!sawChildDir && (sawList || sawWav))
    {
        if (!sawList && sawWav && lockPendingDirScanAttempt())
        {
            // Do not seed a new .wav between the recorder's rename and
            // its list append. That would classify it as a previous boot.
            if (!recorder_isRecording()) uploadList_seedDayFromWavs(dirPath.c_str());
            uploadQueue_unlockPendingDir();
        }
        if (!beforeDayDir.isEmpty() && dirPath >= beforeDayDir)
        {
            return;
        }
        if (newestDayDir.isEmpty() || dirPath > newestDayDir)
        {
            char listPath[64];
            std::snprintf(listPath, sizeof(listPath), "%s/%s", dirPath.c_str(), kUploadListFileName);
            if (sd_bus::exists(listPath))
            {
                newestDayDir = dirPath;
            }
        }
    }
}

static String pickNextFromDayList(const char* dayDir, const char* skipFullPath)
{
    char listPath[64];
    std::snprintf(listPath, sizeof(listPath), "%s/%s", dayDir, kUploadListFileName);
    auto listFile = sd_bus::open(listPath, FILE_READ);
    if (!listFile)
        return String();

    uint32_t offset = uploadList_readIndex(dayDir, listFile);
    const bool fallback = strcmp(dayDir, kFallbackDir) == 0;
    char line[80];
    String chosen;
    while ((!fallback || offset < g_clockOffset.load()) &&
           readLineFromSd(listFile, line, sizeof(line), &offset))
    {
        if (fallback && offset > g_clockOffset.load())
            break;
        trimUploadListRow(line);
        if (!line[0] || !strstr(line, ".wav"))
            continue;
        char fullPath[kMaxUploadPathLength];
        if (!pendingFullPathFromBasename(line, fullPath, sizeof(fullPath)))
            std::snprintf(fullPath, sizeof(fullPath), "%s/%s", dayDir, line);
        if (skipFullPath && strcmp(fullPath, skipFullPath) == 0)
            continue;
        const auto status = sd_bus::pathStatus(fullPath);
        if (status == sd_bus::PathStatus::Error)
            break;
        if (status == sd_bus::PathStatus::Missing)
        {
            // Only repair a move interrupted before cursor commit when
            // absence is explicit and the archived file is confirmed.
            const String inbox = String("/inbox") + String(fullPath).substring(8);
            if (sd_bus::pathStatus(inbox.c_str()) == sd_bus::PathStatus::Present &&
                lockPendingDirRenameAttempt())
            {
                listFile.close();
                if (sd_bus::pathStatus(fullPath) == sd_bus::PathStatus::Missing &&
                    sd_bus::pathStatus(inbox.c_str()) == sd_bus::PathStatus::Present)
                    uploadList_advancePastBasename(dayDir, line);
                uploadQueue_unlockPendingDir();
                listFile = sd_bus::open(listPath, FILE_READ);
                if (!listFile)
                    return String();
            }
            continue;
        }
        chosen = String(fullPath);
        break;
    }
    listFile.close();
    return chosen;
}

// A move retains one pending recording. Reserve its destination in the new
// list before renaming so either side of a power loss is discoverable.
static bool retireListRow(const char* list, uint32_t offset, size_t length)
{
    // Preserve the newline and all other line numbers (including older boots).
    uint8_t spaces[64];
    if (length > sizeof(spaces)) return false;
    memset(spaces, ' ', length);
    auto file = sd_bus::open(list, "r+");
    if (!file) return false;
    const bool ok = file.seek(offset) && file.write(spaces, length) == length;
    file.close();
    return ok;
}

static bool recordingPathUsed(const String &path)
{
    return sd_bus::exists(path) || sd_bus::exists("/inbox" + path.substring(8));
}

String pendingRecordingTarget(time_t epoch, uint64_t startMs)
{
    String path = pendingRecordingPath(recordingBasename(epoch, startMs));
    if (path.isEmpty()) return String();
    const String parent = path.substring(0, path.lastIndexOf('/'));
    if (!sd_bus::exists(parent) && !storage_ensureDirectoryPath(parent.c_str())) return String();
    if (!recordingPathUsed(path)) return path;

    // Reboots can repeat uptime. Keep the actual start tick for reconstruction.
    if (isEpochValid(epoch))
        path = pendingRecordingPath(recordingBasename(epoch, startMs, true));
    else
        path = path.substring(0, path.length() - 4) + "_" + getSessionId() + ".wav";
    return recordingPathUsed(path) ? String() : path;
}

// NetworkTask only, holding the pending directory lock. Read at most one
// current-boot entry per pass. The original stays queued on any failed move.
static bool correctNextRecording()
{
    const uint32_t offset = g_clockOffset;
    char list[64];
    snprintf(list, sizeof(list), "%s/%s", kFallbackDir, kUploadListFileName);
    auto file = sd_bus::open(list, FILE_READ);
    if (!file || !file.seek(offset)) return false;
    const size_t size = file.size();
    char line[80];
    const size_t n = file.read(reinterpret_cast<uint8_t *>(line), sizeof(line));
    file.close();
    if (!n || n > sizeof(line) || size < offset + n) return false;
    char* end = static_cast<char*>(memchr(line, '\n', n));
    if (!end) return false;
    const uint32_t next = offset + (end - line) + 1;
    if (end > line && end[-1] == '\r') --end;
    *end = 0;

    if (line[0] == '!')
    {
        g_clockOffset = next >= size ? kNoOffset : next;
        return true;
    }
    const bool localOnly = line[0] == '#';
    const char* base = localOnly ? line + 1 : line;
    unsigned long long startMs = 0;
    if (sscanf(base, "1970-01-01-00-00-00_%llu", &startMs) != 1) return false;
    const String source = String(kFallbackDir) + "/" + base;
    const time_t epoch = calculateEpochFromMillis(startMs);
    if (!isEpochValid(epoch) || !sd_bus::exists(source)) return false;
    const String destination = pendingRecordingTarget(epoch, startMs);
    char targetList[80];
    if (destination.isEmpty() ||
        !listPathForPendingWav(destination.c_str(), targetList, sizeof(targetList))) return false;
    const char* name = strrchr(destination.c_str(), '/') + 1;
    uint32_t reserved = 0;
    if (localOnly)
    {
        // The legacy scanner seeds all WAVs if no list exists for a day.
        // Establish an empty list before moving a local-only recording.
        if (!sd_bus::exists(targetList))
        {
            auto empty = sd_bus::open(targetList, FILE_APPEND);
            if (!empty) return false;
            empty.close();
        }
    }
    else if (!uploadList_appendBasename(targetList, name, &reserved)) return false;

    const bool moved = sd_bus::rename(source, destination);
    const bool retired = moved ? retireListRow(list, offset, strlen(line))
                               : localOnly || retireListRow(targetList, reserved, strlen(name));
    if (!retired)
    {
        // The ordinary missing-file cursor cleanup will debit this stale row.
        if (!localOnly) g_pendingUploadCount.fetch_add(1, std::memory_order_relaxed);
        logWarnf("[Clock] Could not retire stale upload list row for %s", line);
    }
    if (!moved) return false;
    g_clockOffset = next >= size ? kNoOffset : next;
#if defined(ECHO)
    recorder_updateRecentPath(source, destination, epoch);
#endif
    recordings_correctSummary(source, destination);
    logDebugf("[Clock] Corrected %s -> %s", source.c_str(), destination.c_str());
    return true;
}

void uploadQueue_correctClock()
{
    if ((!g_psramNeedsClock && g_clockOffset == kNoOffset) || !isEpochValid(time(nullptr))) return;
    if (g_psramNeedsClock && g_psramMutex && xSemaphoreTake(g_psramMutex, 0) == pdTRUE)
    {
        g_psramNeedsClock = false;
        for (auto &entry : g_psramQueue)
        {
            if (entry.inUse && !isEpochValid(entry.recordedAtEpoch))
            {
                entry.recordedAtEpoch = calculateEpochFromMillis(entry.recordedAtMs);
                if (!isEpochValid(entry.recordedAtEpoch))
                {
                    g_psramNeedsClock = true;
                    continue;
                }
                // The six slots need not be in chronological order.
                for (const auto &earlier : g_psramQueue)
                {
                    if (earlier.inUse && earlier.recordedAtMs < entry.recordedAtMs &&
                        entry.recordedAtMs - earlier.recordedAtMs < 1000 &&
                        calculateEpochFromMillis(earlier.recordedAtMs) == entry.recordedAtEpoch)
                    {
                        entry.suffix = true;
                        break;
                    }
                }
            }
        }
        xSemaphoreGive(g_psramMutex);
    }
    static uint32_t retryAt = 0;
    if (g_clockOffset == kNoOffset || !isStorageModeSdCard() ||
        (retryAt && int32_t(millis() - retryAt) < 0) || !uploadQueue_lockPendingDir(0)) return;
    retryAt = correctNextRecording() ? 0 : millis() + 1000;
    uploadQueue_unlockPendingDir();
}

bool uploadList_recordFinalized(const char* fullWavPath, bool upload)
{
    if (fullWavPath == nullptr || fullWavPath[0] == '\0' || !isStorageModeSdCard())
    {
        return false;
    }
    char basename[64];
    copyBasenameFromFullPath(fullWavPath, basename, sizeof(basename));
    char listPath[80];
    if (basename[0] == '\0' || !listPathForPendingWav(fullWavPath, listPath, sizeof(listPath)))
    {
        logWarnf("[UploadList] Cannot derive list path for %s", fullWavPath);
        return false;
    }
    if (!lockPendingDirRenameAttempt())
    {
        logWarnf("[UploadList] Failed to lock /pending to append %s", basename);
        return false;
    }
    const bool fallback = strncmp(fullWavPath, kFallbackDir, strlen(kFallbackDir)) == 0;
    if (!upload && fallback)
    {
        // No upload was requested. A comment retains just the name
        // for this boot's clock correction and is ignored by the queue.
        const String comment = String("#") + basename;
        const bool ok = uploadList_appendBasename(listPath, comment.c_str(), nullptr, true);
        uploadQueue_unlockPendingDir();
        return ok;
    }
    const bool ok = !upload || uploadList_appendBasename(listPath, basename, nullptr, fallback);
    if (upload && ok)
    {
        logDebugf("[UploadList] Added %s to %s", basename, listPath);
        g_pendingUploadCount.fetch_add(1, std::memory_order_relaxed);
    }
    uploadQueue_unlockPendingDir();
    return ok;
}

bool uploadList_removePending(const char* fullWavPath)
{
    if (fullWavPath == nullptr || fullWavPath[0] == '\0' || !isStorageModeSdCard())
    {
        return false;
    }
    char basename[64];
    copyBasenameFromFullPath(fullWavPath, basename, sizeof(basename));
    char dayDir[40];
    if (basename[0] == '\0' || !dayDirFromPendingWavPath(fullWavPath, dayDir, sizeof(dayDir)))
    {
        return false;
    }
    if (!lockPendingDirRenameAttempt())
    {
        logWarnf("[UploadList] Failed to lock /pending to remove %s", basename);
        return false;
    }
    const bool ok = uploadList_advancePastBasename(dayDir, basename);
    uploadQueue_unlockPendingDir();
    if (ok)
    {
        logDebugf("[UploadList] Advanced index past %s in %s", basename, dayDir);
    }
    return ok;
}

static void scanPendingCountListLines(const String& dirPath, size_t& count, uint32_t& iterationCount)
{
    if (!lockPendingDirScanAttempt())
    {
        return;
    }
    sd_bus::SdFile dir = sd_bus::open(dirPath);
    uploadQueue_unlockPendingDir();
    if (!dir || !dir.isDirectory())
    {
        if (dir)
        {
            dir.close();
        }
        return;
    }
    while (true)
    {
        if (++iterationCount % 10 == 0)
        {
            esp_task_wdt_reset();
        }
        if (!lockPendingDirScanAttempt())
        {
            break;
        }
        sd_bus::SdFile entry = dir.openNextFile();
        uploadQueue_unlockPendingDir();
        if (!entry)
        {
            break;
        }
        const bool isDir = entry.isDirectory();
        const String nameStr = String(entry.name());
        entry.close();
        if (nameStr.length() == 0 || nameStr == "." || nameStr == "..")
        {
            continue;
        }
        const String fullPath = joinPendingPath(dirPath, nameStr);
        if (isDir)
        {
            scanPendingCountListLines(fullPath, count, iterationCount);
        }
        else if (basenameOnly(nameStr) == kUploadListFileName)
        {
            sd_bus::SdFile listFile = sd_bus::open(fullPath, FILE_READ);
            if (listFile)
            {
                char line[80];
                uint32_t offset = uploadList_readIndex(dirPath.c_str(), listFile, true);
                while (readLineFromSd(listFile, line, sizeof(line), &offset))
                {
                    trimUploadListRow(line);
                    if (line[0] != '\0')
                        ++count;
                    if (++iterationCount % 32 == 0)
                    {
                        esp_task_wdt_reset();
                        vTaskDelay(1);
                    }
                }
                listFile.close();
            }
        }
    }
    esp_task_wdt_reset();
    dir.close();
}

static bool findFirstTmpPending(const String& dirPath, const String& skipPath, String& outFullPath, size_t& tmpFileCount,
                                uint32_t& iterationCount)
{
    if (!lockPendingDirScanAttempt())
    {
        return false;
    }
    sd_bus::SdFile dir = sd_bus::open(dirPath);
    uploadQueue_unlockPendingDir();
    if (!dir || !dir.isDirectory())
    {
        if (dir)
        {
            dir.close();
        }
        return false;
    }
    while (true)
    {
        if (++iterationCount % 10 == 0)
        {
            esp_task_wdt_reset();
        }
        if (!lockPendingDirScanAttempt())
        {
            break;
        }
        sd_bus::SdFile entry = dir.openNextFile();
        uploadQueue_unlockPendingDir();
        if (!entry)
        {
            break;
        }
        const bool isDir = entry.isDirectory();
        const String nameStr = String(entry.name());
        entry.close();
        if (nameStr.length() == 0 || nameStr == "." || nameStr == "..")
        {
            continue;
        }
        const String fullPath = joinPendingPath(dirPath, nameStr);
        if (isDir)
        {
            if (findFirstTmpPending(fullPath, skipPath, outFullPath, tmpFileCount, iterationCount))
            {
                dir.close();
                return true;
            }
            continue;
        }
        const String justName = basenameOnly(nameStr);
        if (justName.endsWith(".tmp"))
        {
            tmpFileCount++;
            if (!skipPath.isEmpty() && fullPath == skipPath)
            {
                continue;
            }
            outFullPath = fullPath;
            dir.close();
            return true;
        }
    }
    esp_task_wdt_reset();
    dir.close();
    return false;
}

// Next pending upload from per-day upload_list files (newest day first). Does not load the backlog into RAM.
String uploadQueue_getNextFile(const char* skipFullPath) {
    if (!isStorageModeSdCard()) {
        return String();
    }
    if (shouldDeferPendingFilesystemScan()) {
        logDebugf("[UploadQueue] defer upload_list read (upload already active)");
        return String();
    }
    if (!sd_bus::exists(kPendingDir)) {
        return String();
    }

    // Fast path: upload_list lives at /pending/YYYY/MM/DD/upload_list — use UTC today, no tree walk.
    time_t now = 0;
    time(&now);
    if (isEpochValid(now))
    {
        struct tm timeinfo;
        gmtime_r(&now, &timeinfo);
        char todayDir[40];
        std::snprintf(todayDir, sizeof(todayDir), "/pending/%04d/%02d/%02d",
                      timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday);
        String chosen = pickNextFromDayList(todayDir, skipFullPath);
        if (!chosen.isEmpty())
        {
            logDebugf("[UploadQueue] Selected from %s/%s: %s", todayDir, kUploadListFileName, chosen.c_str());
            return chosen;
        }
    }

    String newestDay;
    uint32_t iterationCount = 0;
    findNewestDayDir(String(kPendingDir), newestDay, iterationCount);
    while (!newestDay.isEmpty()) {
        String chosen = pickNextFromDayList(newestDay.c_str(), skipFullPath);
        if (!chosen.isEmpty()) {
            logDebugf("[UploadQueue] Selected from %s/%s: %s", newestDay.c_str(), kUploadListFileName, chosen.c_str());
            return chosen;
        }
        String nextDay;
        findNewestDayDir(String(kPendingDir), nextDay, iterationCount, newestDay);
        newestDay = nextDay;
    }
    logDebugf("[UploadQueue] No pending names in per-day upload_list files");
    return String();
}

// Internal helper to move file to inbox and return destination path
static String moveFileToInbox(const char* path) {
    if (path == nullptr || strlen(path) == 0) {
        return String();
    }
    
    if (!isStorageModeSdCard()) {
        return String();
    }
    
    if (!sd_bus::exists(path)) {
        return String();
    }
    
    // Extract filename from path (e.g., "2025-11-26-14-30-45.wav")
    String srcPath = path;
    int lastSlash = srcPath.lastIndexOf('/');
    String filename = (lastSlash >= 0) ? srcPath.substring(lastSlash + 1) : srcPath;
    
    // Parse date from filename: YYYY-MM-DD-HH-MM-SS.wav
    // Extract YYYY, MM, DD
    if (filename.length() < 19) {
        // An invalid path is not permission to delete the recording.
        return String();
    }
    
    String year = filename.substring(0, 4);
    String month = filename.substring(5, 7);
    String day = filename.substring(8, 10);
    
    // Build destination path: /inbox/YYYY/MM/DD/filename
    String destDir = "/inbox/" + year + "/" + month + "/" + day;
    String destPath = destDir + "/" + filename;
    
    // Create directory structure
    if (!storage_ensureDirectoryPath(destDir.c_str())) {
        logErrorf("[UploadQueue] Failed to create inbox directory: %s\n", destDir.c_str());
        return String();
    }
    
    // Never overwrite a different local recording on an archive collision.
    if (sd_bus::pathStatus(destPath.c_str()) != sd_bus::PathStatus::Missing)
        return String();

    // Move file (rename)
    logDebugf("[UploadQueue] Moving file to inbox: %s -> %s", path, destPath.c_str());
    if (sd_bus::rename(path, destPath.c_str())) {
        logDebugf("[UploadQueue] File moved successfully: %s", destPath.c_str());
        return destPath;
    }
    
    logErrorf("[UploadQueue] Failed to move file; retained in pending: %s\n", path);
    return String();
}

bool uploadQueue_markUploaded(const char* path) {
    if (!isStorageModeSdCard()) {
        return true; // In PSRAM mode, consider it "uploaded" (already handled)
    }
    if (!lockPendingDirRenameAttempt()) {
        logDebugf("[UploadTask] skip reason=mutex_timeout (markUploaded)");
        return false;
    }
    String destPath = moveFileToInbox(path);
    const bool ok = !destPath.isEmpty();
    if (ok) {
        char basename[64];
        copyBasenameFromFullPath(path, basename, sizeof(basename));
        char dayDir[40];
        if (basename[0] != '\0' && dayDirFromPendingWavPath(path, dayDir, sizeof(dayDir))) {
            if (!uploadList_advancePastBasename(dayDir, basename)) {
                uploadQueue_unlockPendingDir();
                return false;
            }
        }
    }
    uploadQueue_unlockPendingDir();
    return ok;
}

bool uploadQueue_markUploadedWithRecord(const char* path, const UploadIndexRecord& record) {
    if (!isStorageModeSdCard()) {
        return true; // In PSRAM mode, consider it "uploaded" (already handled)
    }
    if (!lockPendingDirRenameAttempt()) {
        logDebugf("[UploadTask] skip reason=mutex_timeout (markUploadedWithRecord)");
        return false;
    }
    String destPath = moveFileToInbox(path);
    if (!destPath.isEmpty()) {
        char basename[64];
        copyBasenameFromFullPath(path, basename, sizeof(basename));
        char dayDir[40];
        if (basename[0] != '\0' && dayDirFromPendingWavPath(path, dayDir, sizeof(dayDir))) {
            if (!uploadList_advancePastBasename(dayDir, basename)) {
                uploadQueue_unlockPendingDir();
                return false;
            }
        }
    }
    if (destPath.isEmpty()) {
        uploadQueue_unlockPendingDir();
        return false;
    }

    // Release /pending mutex before index I/O: append writes /inbox/.../index.json and can be slow on SD;
    // holding g_pendingDirMutex here blocked the recorder and caused "Failed to lock /pending directory".
    uploadQueue_unlockPendingDir();
    uploadQueue_appendToIndex(destPath.c_str(), record);
    return true;
}

// Append a record to the daily index.json file (JSONL format - one JSON per line)
// Called after a file is successfully uploaded and moved to inbox
bool uploadQueue_appendToIndex(const char* inboxPath, const UploadIndexRecord& record)
{
    if (inboxPath == nullptr || strlen(inboxPath) == 0) {
        return false;
    }
    
    if (!isStorageModeSdCard()) {
        return false;
    }
    
    // Extract date from path: /inbox/YYYY/MM/DD/filename.wav
    int year = 0, month = 0, day = 0;
    if (sscanf(inboxPath, "/inbox/%d/%d/%d/", &year, &month, &day) != 3) {
        return false;
    }
    
    // Build index file path: /inbox/YYYY/MM/DD/index.json
    char indexPath[64];
    snprintf(indexPath, sizeof(indexPath), "/inbox/%04d/%02d/%02d/index.json", year, month, day);
    
    // Build single-line JSON record
    StaticJsonDocument<1024> doc;
    
    // Extract filename from path
    String pathStr = inboxPath;
    int lastSlash = pathStr.lastIndexOf('/');
    String filename = (lastSlash >= 0) ? pathStr.substring(lastSlash + 1) : pathStr;
    
    doc["filename"] = filename;
    doc["path"] = inboxPath;
    
    // Recorder info
    JsonObject recorder = doc.createNestedObject("recorder");
    recorder["id"] = getDeviceId();
    recorder["trigger"] = 1;
    if (strlen(record.endReason) > 0) {
        recorder["endReason"] = record.endReason;
    }
    recorder["duration"] = record.durationMs / 1000;
    recorder["durationMs"] = record.durationMs;
    recorder["size"] = static_cast<uint32_t>(record.fileSize);
    recorder["dataBytes"] = static_cast<uint32_t>(record.sizeBytes);
    if (record.timestamp[0]) recorder["timestamp"] = record.timestamp;
    recorder["path"] = filename;
    if (record.peakDb > -120.0f) {
        recorder["decibel"] = record.peakDb;
    }
    
    // Dock info
    JsonObject dock = doc.createNestedObject("dock");
    dock["id"] = getDeviceId();
    
    // User info
    JsonObject user = doc.createNestedObject("user");
    user["name"] = getDeviceId();
    
    // Upload timestamp
    doc["uploadedAt"] = record.uploadedAtTimestamp;
    doc["uploadedAtEpoch"] = static_cast<unsigned long>(record.uploadedAtEpoch);
    
    // Append to file (each record is one line)
    sd_bus::SdFile indexFile = sd_bus::open(indexPath, FILE_APPEND);
    if (!indexFile) {
        logErrorf("[UploadQueue] Failed to open index file for appending: %s\n", indexPath);
        return false;
    }
    
    serializeJson(doc, indexFile);
    indexFile.println(); // Newline after each JSON record
    indexFile.close();
    
    return true;
}

size_t uploadQueue_getPendingCount() {
    if (!isStorageModeSdCard()) {
        return 0;
    }
    return g_pendingUploadCount.load(std::memory_order_acquire);
}

bool uploadQueue_fileExists(const char* path) {
    if (path == nullptr || strlen(path) == 0) {
        return false;
    }
    if (!isStorageModeSdCard()) {
        return false;
    }
    return sd_bus::exists(path);
}

// Helper function to move a single .tmp file to trash
// Returns true if file was processed, false if no file found or file is currently being recorded
static bool moveOneTempFileToTrash() {
    if (!isStorageModeSdCard()) {
        return false;
    }
    if (shouldDeferTempFileCleanup()) {
        return false;
    }
    if (!sd_bus::exists(kPendingDir)) {
        logDebugf("[UploadQueue] /pending directory does not exist, skipping .tmp cleanup");
        return false;
    }
    String currentRecordingPath = recorder_getCurrentRecordingPath();
    if (!currentRecordingPath.isEmpty()) {
        logDebugf("[UploadQueue] Current recording active: %s (will skip this file)", currentRecordingPath.c_str());
    }
    logDebugf("[UploadQueue] Scanning /pending tree for .tmp files to cleanup");
    String foundPath;
    size_t tmpFileCount = 0;
    uint32_t iterationCount = 0;
    if (!findFirstTmpPending(String(kPendingDir), currentRecordingPath, foundPath, tmpFileCount, iterationCount)) {
        logDebugf("[UploadQueue] No .tmp files to cleanup (found %zu .tmp files, all skipped or none exist)", tmpFileCount);
        return false;
    }

    if (!lockPendingDirRenameAttempt()) {
        return false;
    }
    
    logDebugf("[UploadQueue] Processing .tmp file for cleanup: %s", foundPath.c_str());
    
    // Extract filename from path
    int lastSlash = foundPath.lastIndexOf('/');
    String filename = (lastSlash >= 0) ? foundPath.substring(lastSlash + 1) : foundPath;
    
    // Try to parse date from filename: YYYY-MM-DD-HH-MM-SS.tmp
    String year, month, day;
    if (filename.length() >= 19) {
        year = filename.substring(0, 4);
        month = filename.substring(5, 7);
        day = filename.substring(8, 10);
    } else {
        // Fallback: use current date if filename doesn't match expected format
        time_t now = 0;
        time(&now);
        if (now > 0) {
            struct tm timeinfo;
            gmtime_r(&now, &timeinfo);
            char yearStr[8], monthStr[8], dayStr[8];
            snprintf(yearStr, sizeof(yearStr), "%04d", timeinfo.tm_year + 1900);
            snprintf(monthStr, sizeof(monthStr), "%02d", timeinfo.tm_mon + 1);
            snprintf(dayStr, sizeof(dayStr), "%02d", timeinfo.tm_mday);
            year = String(yearStr);
            month = String(monthStr);
            day = String(dayStr);
        } else {
            // Last resort: use "unknown" date
            year = "unknown";
            month = "01";
            day = "01";
        }
    }
    
    // Build destination path: /trash/YYYY/MM/DD/filename.tmp
    String destDir = String(kTrashDir) + "/" + year + "/" + month + "/" + day;
    String destPath = destDir + "/" + filename;
    
    // Create directory structure
    if (!storage_ensureDirectoryPath(destDir.c_str())) {
        logErrorf("[UploadQueue] Failed to create trash directory: %s\n", destDir.c_str());
        sd_bus::remove(foundPath);
        uploadQueue_unlockPendingDir();
        return true;
    }
    
    logDebugf("[UploadQueue] Moving .tmp file to trash: %s -> %s", foundPath.c_str(), destPath.c_str());
    if (sd_bus::rename(foundPath, destPath.c_str())) {
        logInfof("[UploadQueue] Successfully moved .tmp file to trash: %s -> %s", foundPath.c_str(), destPath.c_str());
        uploadQueue_unlockPendingDir();
        return true;
    } else {
        logErrorf("[UploadQueue] Failed to move .tmp file to trash, deleting instead: %s\n", foundPath.c_str());
        if (sd_bus::remove(foundPath)) {
            logDebugf("[UploadQueue] Deleted .tmp file: %s", foundPath.c_str());
        } else {
            logErrorf("[UploadQueue] Failed to delete .tmp file: %s", foundPath.c_str());
        }
        uploadQueue_unlockPendingDir();
        return true;
    }
}

// Clean up ONE .tmp file by moving it to /trash/YYYY/MM/DD/
// Returns true if a file was processed, false if no files to process
bool uploadQueue_cleanupOneTempFile() {
    return moveOneTempFileToTrash();
}

// Clean up .tmp files by moving them to /trash/YYYY/MM/DD/
// Processes files one at a time with 10 second delays to avoid hanging
bool uploadQueue_cleanupTempFiles() {
    if (!isStorageModeSdCard()) {
        return true; // Not applicable in PSRAM mode
    }
    
    if (!sd_bus::exists(kPendingDir)) {
        return true; // No pending directory, nothing to clean
    }
    
    size_t movedCount = 0;
    constexpr uint32_t kCleanupDelayMs = 10000; // 10 seconds between files
    
    // Process files one at a time with delays
    while (true) {
        if (moveOneTempFileToTrash()) {
            movedCount++;
            // Wait 10 seconds before processing next file
            delay(kCleanupDelayMs);
        } else {
            // No more files to process
            break;
        }
    }
    
    if (movedCount > 0) {
        logInfof("[UploadQueue] Cleaned up %zu .tmp file(s) from /pending", movedCount);
    }
    
    return true;
}
