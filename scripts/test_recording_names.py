"""Host regression for recorder naming, SD/PSRAM queues and HTTP multipart fields.

Run python3 scripts/test_recording_names.py. Requires a C++17 compiler. The
clock, SD bus and FreeRTOS are stand-ins. Exercise the firmware implementations
directly, including its cursor, upload request construction and multipart code.
"""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]


def part(name, start, end):
    text = (root / "src" / name).read_text()
    i = text.index(start)
    return text[i:text.index(end, i)]


code = r"""
#include <ArduinoJson.h>
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <string>
#include <sys/time.h>
struct String : std::string {
    using std::string::string;
    String(std::string s):std::string(s){}
    String substring(size_t i, size_t end=npos) const {return substr(i, end-i);}
    bool isEmpty() const {return empty();}
    char charAt(size_t i) const {return at(i);}
    int lastIndexOf(char c) const {return int(rfind(c));}
    bool startsWith(String s) const {return find(s)==0;}
    bool endsWith(String s) const {return size()>=s.size() && substr(size()-s.size())==s;}
    void toLowerCase(){for (auto &c:*this) c=tolower(c);}
    void toCharArray(char *p, size_t n) const {assert(size()<n); strcpy(p,c_str());}
    void trim(){assert(!empty());}
};
uint64_t uptime, utc;
uint64_t esp_timer_get_time(){return uptime*1000;}
uint32_t millis(){return uptime;}
int fakeNow(timeval *v,void*){v->tv_sec=utc/1000;v->tv_usec=utc%1000*1000;return 0;}
#define gettimeofday fakeNow
#define time(p) (utc/1000)
#define logDebugf(...)
#define logWarnf(...)
#define logErrorf(...)
#define pdMS_TO_TICKS(x) 0
const bool pdTRUE=true;
void esp_task_wdt_reset(){}
void vTaskDelay(unsigned){}
bool xSemaphoreTake(void*,int){return true;}
void xSemaphoreGive(void*){}
bool lockPendingDirRenameAttempt(){return true;}
bool uploadQueue_lockPendingDir(int){return true;}
void uploadQueue_unlockPendingDir(){}
bool isStorageModeSdCard(){return true;}
bool isRecordingModeSdCard(){return true;}
bool storage_ensureDirectoryPath(const char*){return true;}
String getSessionId(){return "12345678";}
String getDeviceId(){return "device";}
struct Wifi {
    Wifi localIP(){return *this;}
    String toString(){return "127.0.0.1";}
} WiFi;
struct WaveHeader { uint8_t bytes[44]; };
struct { struct { unsigned sampleRate=8000; } audio; } appSettings;
#define FILE_READ "r"
#define FILE_APPEND "a"
#define FILE_WRITE "w"
namespace sd_bus {
    std::map<String,String> files;
    bool failRename=false, failAppend=false;
    bool exists(String p){return files.count(p);}
    enum class PathStatus { Present, Missing, Error };
    PathStatus pathStatus(const char* p){return exists(p)?PathStatus::Present:PathStatus::Missing;}
    bool remove(String p){return files.erase(p);}
    bool rename(String a,String b){
        if(failRename || exists(b) || !exists(a)) return false;
        files[b]=files[a]; files.erase(a); return true;
    }
    struct SdFile {
        String path;
        size_t pos=0;
        operator bool(){return exists(path);}
        size_t size(){return files[path].size();}
        size_t available(){return size()-pos;}
        int read(){return available()?files[path][pos++]:-1;}
        size_t read(uint8_t* p,size_t n){
            const size_t k=std::min(available(),n);
            memcpy(p,files[path].data()+pos,k);pos+=k;return k;
        }
        bool seek(size_t i){pos=i;return pos<=size();}
        size_t write(const uint8_t* p,size_t n){
            files[path].replace(pos,n,(const char*)p,n);pos+=n;return n;
        }
        size_t write(uint8_t c){return write(&c,1);}
        size_t println(String s=""){
            s+="\r\n";return write((const uint8_t*)s.data(),s.size());
        }
        void printf(const char* fmt,unsigned long v){
            char buf[32];int n=snprintf(buf,sizeof(buf),fmt,v);
            write((const uint8_t*)buf,n);
        }
        void flush(){}
        void close(){}
    };
    SdFile open(String p,String mode){
        if(mode=="a"){
            if(failAppend) return {};
            return {p,files[p].size()};
        }
        if(mode=="w")files[p].clear();
        return {p};
    }
}
"""
common, queue, handler = "common.cpp", "upload_queue.cpp", "networkHandller.cpp"
code += part("common.h", "constexpr time_t kMinimumValidEpochSeconds", "constexpr unsigned long kNtp")
code += part("network.h", "constexpr size_t kMaxUploadPathLength", "void network_")
code += part("common.h", "struct RecordingsSummaryLine", "// Catalog on SD")
code += part("upload_queue.h", "struct PsramQueueEntry", "// PSRAM queue functions")
code += part(common, "bool parseUnsignedNumber(", "bool synchronizeClockWithNtp()")
code += part(common, "String formatIsoTimestamp(", "String formatIsoTimestampWithMs(")
code += part(common, "uint64_t recordingUptimeMs()", "// Storage health metrics").replace(
    "bool suffix)", "bool suffix = false)")
code += part(common, "bool inbox_parseWavBasenameUtcEpoch(", "bool storage_ensureDirectoryPath")
code += part(common, "bool pendingWavToPredictedInboxPath(", "void recordings_deleteSummaryForDay").replace(
    ".as<String>()", ".as<std::string>()")
code += part(queue, "static std::atomic<size_t> g_pendingUploadCount", "// Startup recovery only")
code += r"""
PsramQueueEntry g_psramQueue[kPsramQueueMaxEntries];
bool g_psramQueueInitialized=true;
void psramQueue_begin(){}
void* g_psramMutex=&g_psramQueue;
std::atomic<PsramQueueEntry*> g_entryInUpload{nullptr};
"""
code += part(queue, "bool psramQueue_addRecording(", "void psramQueue_releaseEntry")
code += part(queue, "static void copyBasenameFromFullPath", "static void uploadList_seedDayFromWavs")
code += part(queue, "static String pickNextFromDayList", "static void scanPendingCountListLines")
code += part(queue, "static String moveFileToInbox", "bool uploadQueue_markUploadedWithRecord")
code += r"""
uint64_t recordingStartMs;
time_t recordingStartEpoch;
bool psramNameSuffix, ramMode;
bool isRecordingModePsram(){return ramMode;}
time_t recorder_getLastRecordingEpoch(){return 0;}
void beginClip(uint32_t detectedAtMs, uint32_t preAppliedMs){
    uint32_t currentPreRecordMsApplied=0;
    String currentRecordingPath;
    bool isRecording=true;
"""
rec = "recorder.cpp"
code += part(rec, "        const uint64_t nowMs = recordingUptimeMs();", '        String message = "[Record]')
code += part(rec, "        recordingStartMs = triggerMs;", "        lastSoundMs = detectedAtMs;")
code += "{\n"
code += part(rec, "            if (preAppliedMs > 0)", '        logDebugf("[Record] Recording started successfully')
code += "}\nvoid finishClip(){\n"
code += part(rec, "        if (!isEpochValid(recordingStartEpoch))", "        String finishedRecordingPath")
code += "}\n"
code += "UploadRequest fromRam(PsramQueueEntry *entry){\n"
code += part(handler, "        UploadRequest request = {};", '        logDebugf("[UploadTask] Processing PSRAM')
code += "return request;}\nUploadRequest fromSd(String filePath){size_t fileSize=128;\n"
code += part(handler, "    UploadRequest request = {};\n    time_t epoch", "    network_updateRssi();")
code += r"""
return request;}
String multipart(UploadRequest request,bool sendTags){
    String sourcePath=request.path;
    size_t fileSize=request.fileSize;
"""
code += part("network.cpp", 'const String boundary = "----BoondockBoundary";', "String closing = lineBreak")
code += r"""
    return macPart+filenamePart+timestampPart+tagsPart+fileHeader+"PCM";
}
void verify(UploadRequest r,String name,String stamp){
    assert(name==r.path || String(r.path).endsWith("/"+name));
    for(bool tags : {false,true}){
        auto body=multipart(r,tags);
        assert(body.find("name=\"filename\"\r\n\r\n"+name+"\r\n")!=String::npos);
        assert(body.find("filename=\""+name+"\"\r\n")!=String::npos);
        if(stamp.empty()){
            assert(body.find("\"timestamp\"")==String::npos);
        } else {
            assert(body.find("name=\"timestamp\"\r\n\r\n"+stamp+"\r\n")!=String::npos);
            if(tags) assert(body.find("\"timestamp\":\""+stamp+"\"")!=String::npos);
        }
    }
}
int main(){
    using namespace sd_bus;
    uptime=15000; utc=0;
    for (bool ram : {false,true}){
        ramMode=ram;
        for (bool alreadySynced : {false,true}){
            utc=alreadySynced?1797120000200ULL:0;
            beginClip(3000,500);
            assert(recordingStartMs==2500);
            assert(recordingStartEpoch==(alreadySynced?1797119987:0));
            utc=1797120000200ULL;
            finishClip();
            assert(recordingStartEpoch==1797119987);
            assert(recordingBasename(recordingStartEpoch,recordingStartMs)=="2026-12-12-23-59-47.wav");
        }
    }
    utc=0;
    assert(formatIsoTimestamp(0,4294967297ULL)=="ms-4294967297");
    const String oldName="1970-01-01-00-00-00_2500.wav";
    const String old=pendingRecordingPath(oldName);
    const String list=String(kFallbackDir)+"/upload_list";
    files[old]="prior boot";
    files[list]=oldName+"\r\n";
    g_pendingUploadCount=1;
    auto add=[](uint64_t ms, bool upload=true){
        auto p=pendingRecordingTarget(0,ms);
        assert(!p.empty() && !exists(p));
        files[p]="new audio";
        RecordingsSummaryLine row;
        row.pendingPath=p;row.durationMs=4100;row.sampleRate=8000;row.endReason="silence";
        assert(pendingWavToPredictedInboxPath(p,row.inboxPath));
        assert(recordings_appendSummaryLine(row));
        assert(uploadList_recordFinalized(p.c_str(),upload));
        return p;
    };
    auto a=add(2500), b=add(4200), local=add(6500,false);
    assert(a!=old && files[old]=="prior boot");
    uint8_t data[128]={};
    assert(psramQueue_addRecording(data,sizeof(data),4100,-40,0,2600,false));
    assert(psramQueue_addRecording(data,sizeof(data),4100,-40,0,2500,false));
    uploadQueue_correctClock();
    assert(!psramQueue_getNextEntry());
    assert(pickNextFromDayList(kFallbackDir,nullptr)==old);
    assert(pickNextFromDayList(kFallbackDir,old.c_str()).empty());
    verify(fromSd(old),oldName,"");

    utc=1797120000200ULL; // Dec 13 00:00:00.200 UTC
    assert(calculateEpochFromMillis(2500)==1797119987);
    assert(calculateEpochFromMillis(15001)==0);
    failAppend=true; uploadQueue_correctClock();failAppend=false;
    assert(exists(a)&&exists(b)&&g_pendingUploadCount==3);
    uptime+=1001;utc+=1001;failRename=true;uploadQueue_correctClock();failRename=false;
    assert(exists(a)&&exists(b)&&g_pendingUploadCount==3);
    uptime+=1001;utc+=1001;uploadQueue_correctClock();uploadQueue_correctClock();
    const String name="2026-12-12-23-59-47.wav", stamp="2026-12-12T23:59:47Z";
    const String path=pendingRecordingPath(name);
    const char *day="/pending/2026/12/12";
    assert(!exists(a)&&!exists(b)&&exists(path)&&files[old]=="prior boot");
    assert(pickNextFromDayList(kFallbackDir,nullptr)==old);
    verify(fromSd(old),oldName,"");
    assert(pickNextFromDayList(day,nullptr)==path);
    assert(g_pendingUploadCount==3);
    uploadQueue_correctClock();
    assert(!exists(local)&&exists(pendingRecordingPath("2026-12-12-23-59-51.wav")));
    assert(g_pendingUploadCount==3);
    verify(fromSd(path),name,stamp);
    auto e=psramQueue_getNextEntry();
    assert(e&&e->recordedAtEpoch==1797119987);
    verify(fromRam(e),name,stamp);
    psramQueue_finishAttempt(e);
    verify(fromRam(psramQueue_getNextEntry()),name,stamp);
    psramQueue_finishAttempt(e);e->inUse=false;
    verify(fromRam(psramQueue_getNextEntry()),"2026-12-12-23-59-47_2600.wav",stamp);
    assert(files["/recordings/2026/12/12/summary.json"].find(name)!=String::npos);
    assert(uploadQueue_markUploaded(path.c_str())&&g_pendingUploadCount==2);
    assert(files["/inbox/2026/12/12/"+name]=="new audio");
    auto next=pickNextFromDayList(day,nullptr);
    verify(fromSd(next),"2026-12-12-23-59-49.wav","2026-12-12T23:59:49Z");
    assert(uploadList_removePending(next.c_str())&&g_pendingUploadCount==1);
    assert(pickNextFromDayList(day,nullptr).empty());
    assert(uploadQueue_markUploaded(old.c_str())&&g_pendingUploadCount==0);
    assert(files["/inbox/1970/01/01/"+oldName]=="prior boot");
    utc=0;
    const String acrossBoot=add(7100);
    assert(pickNextFromDayList(kFallbackDir,nullptr).empty());
    // Power loss resets RAM. A new boot's UTC must never be applied to this file.
    g_clockOffset=kNoOffset;
    firstUnsyncedSummary=UINT32_MAX;
    utc=1797120002202ULL;
    uploadQueue_correctClock();
    assert(pickNextFromDayList(kFallbackDir,nullptr)==acrossBoot);
    verify(fromSd(acrossBoot),"1970-01-01-00-00-00_7100.wav","");
    assert(uploadQueue_markUploaded(acrossBoot.c_str())&&g_pendingUploadCount==0);
    const auto collision=pendingRecordingTarget(1797119987,2501);
    verify(fromSd(collision),"2026-12-12-23-59-47_2501.wav",stamp);
    uptime+=4294967296ULL;
    beginClip(3000,500);finishClip();
    assert(recordingStartMs==4294969796ULL&&recordingStartEpoch==1797119987);
    assert(calculateEpochFromMillis(4294969796ULL)==1797119987);
    assert(recordingBasename(0,4294969796ULL)=="1970-01-01-00-00-00_4294969796.wav");
    puts("PASS: SD, PSRAM, previous boot, clock rollover, retries, cursor, catalog and multipart fields");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "test"
    subprocess.run(["c++", "-I", root / "lib/ArduinoJson/src", "-std=c++17", "-x", "c++",
                    "-", "-o", exe], input=code, text=True, check=True)
    subprocess.run([exe], check=True)
