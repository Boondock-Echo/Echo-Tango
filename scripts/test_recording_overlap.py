"""Run with python3 scripts/test_recording_overlap.py and a host C++17 compiler.

Exercise recorder.cpp's real history, PSRAM writer and split logic. Substitute
memory for the SD file, and stub hardware, event transport and storage setup.
"""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "src/recorder.cpp").read_text()


def section(start, end):
    pos = source.index(start)
    return source[pos:source.index(end, pos)]


test = r"""
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <ctime>

constexpr size_t kMonoBufferSamples = 512;
constexpr size_t kPreRecordBufferSamples = 40000;
struct WaveHeader { uint8_t bytes[44]; };
struct {
    struct {
        uint32_t sampleRate = 8000, preRecordMs, maxRecordingMs;
        uint32_t minRecordingMs = 1000, silenceThresholdMs = 2000;
    } audio;
} appSettings;
int16_t preRecordRing[kPreRecordBufferSamples], preRecordScratch[kPreRecordBufferSamples];
size_t preRecordRingWriteIndex, preRecordRingCount;
bool ensurePreRecordBuffers() { return true; }
float calculateDb(const int16_t*, size_t) { return -30; }
float currentRecordingMaxDb;
bool psram, currentRecordingFile, isRecording, isSampleRecording;
bool isRecordingModePsram() { return psram; }
size_t recordedBytes, psramRecordingCapacity, psramRecordingOffset;
uint8_t *psramRecordingBuffer;
unsigned long recordingStartMs, lastSoundMs;
std::vector<int16_t> memory, sd;
std::vector<std::vector<int16_t>> clips;
unsigned beginEvents;
void appendAudioSamples(const int16_t *samples, size_t byteCount) {
"""
test += section("        // PSRAM mode - write to PSRAM buffer", "        // SD card mode - write once")
test += r"""
    sd.insert(sd.end(), samples, samples + byteCount / 2);
    recordedBytes += byteCount;
}
"""
test += section("    void pushPreRecordSamples(", "    float pushDbAndGetAverage(")
test += r"""
void finalizeRecording(bool, const char*) {
    if (psram) {
        assert(psramRecordingOffset <= psramRecordingCapacity);
        auto first = memory.begin() + sizeof(WaveHeader) / 2;
        clips.emplace_back(first, first + recordedBytes / 2);
    } else {
        clips.push_back(sd);
    }
    isRecording = isSampleRecording = false;
    recordedBytes = 0;
}
void startRecording(float, unsigned long now, size_t previousClipSamples = 0) {
    sd.clear();
    const auto maxMs = std::min(30000U, appSettings.audio.maxRecordingMs);
    memory.resize(sizeof(WaveHeader)/2 + maxMs * 8);
    psramRecordingCapacity = memory.size() * 2;
    psramRecordingOffset = sizeof(WaveHeader);
    psramRecordingBuffer = reinterpret_cast<uint8_t*>(memory.data());
    currentRecordingFile = !psram;
    isRecording = true;
    recordedBytes = 0;
    lastSoundMs = now;
    recordingStartMs = now;
    uint32_t currentPreRecordMsApplied = 0;
    #define logDebugf(...)
    #define calculateEpochFromMillis(x) 0
    time_t recordingStartEpoch = 0;
"""
test += section("        const bool prependPreRecord =", "                logDebugf(\"[Record] Pre-record audio applied")
test += r"""
        }
    }
    if (prependPreRecord) ++beginEvents;
}
void process(int16_t *recordingBuffer, size_t monoSamples, unsigned long now, bool isSound) {
    float smoothedDb = -30;
"""
test += section("        // Only commit the prefix", "    uint8_t codecGainLevelFromDb")
test += r"""
int16_t audio(uint32_t i) { return int16_t((i * 2654435761U) >> 16); }
void check(bool inRam, unsigned pre, unsigned duration, unsigned history, size_t block, bool sample) {
    const size_t limit = 8 * (inRam ? std::min(30000U, duration) : duration);
    const size_t overlap = std::min(size_t(pre) * 8, limit - kMonoBufferSamples);
    appSettings.audio.preRecordMs = pre;
    appSettings.audio.maxRecordingMs = duration;
    psram = inRam;
    preRecordRingCount = preRecordRingWriteIndex = beginEvents = 0;
    isSampleRecording = sample;
    clips.clear();
    for (unsigned i=0; i<history; ++i) {
        const int16_t x = audio(i);
        pushPreRecordSamples(&x, 1);
    }
    size_t input = history;
    size_t first = input - std::min(input, overlap);
    startRecording(-30, 10000);
    const size_t count = sample ? 1 : 4;
    while (clips.size() < count) {
        assert(isRecording && input < history + count * limit + 512);
        int16_t chunk[512];
        for (size_t j=0; j<block; ++j) chunk[j] = audio(input++);
        process(chunk, block, 10000 + (input-history)/8, true);
    }
    assert(beginEvents == 1 && isRecording == !sample);
    if (!sample) finalizeRecording(true, "test");
    for (size_t n=0; n<clips.size(); ++n) {
        auto &clip = clips[n];
        if (n<count) assert(clip.size() == limit);
        if (n) {
            assert(clip.size() >= overlap);
            assert(std::equal(clip.begin(), clip.begin()+overlap, clips[n-1].end()-overlap));
        }
        for (size_t j=0; j<clip.size(); ++j) assert(clip[j] == audio(first+j));
        first += clip.size();
        if (n+1<clips.size()) first -= overlap;
    }
    if (!sample) assert(first == input);
    const auto valid = copyRecentPreRecordSamples(preRecordScratch, kPreRecordBufferSamples);
    for(size_t j=0; j<valid; ++j) assert(preRecordScratch[j] == audio(input-valid+j));
}
int main() {
    for (bool ram : {false,true}) {
        for (unsigned ms : {0U,500U,3000U,5000U}) {
            for (size_t block : {512U, 257U, 400U}) {
                check(ram, ms, 30000, 45000, block, false);
                check(ram, ms, 1000, 1200, block, false);
            }
        }
        check(ram, 500, 60000, 0, 512, false);
        check(ram, 500, 30000, 45000, 512, true);
    }
    puts("52 SD and PSRAM cases passed");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "overlap"
    subprocess.run(["c++", "-std=c++17", "-O1", "-x", "c++", "-", "-o", exe],
                   input=test, text=True, check=True)
    subprocess.run([exe], check=True)
