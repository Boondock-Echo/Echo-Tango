"""Host regression for byte-offset upload queues; no Arduino dependencies.

Run: python3 scripts/test_upload_list_cursor.py
Extracts the actual firmware functions; SD and FreeRTOS are mocked.
"""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "src/upload_queue.cpp").read_text()


def part(start, end):
    i = source.index(start)
    return source[i:source.index(end, i)]


code = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
struct String : std::string {
    using std::string::string;
    String(std::string s): std::string(s) {}
    String substring(size_t i, size_t end=npos) const { return substr(i,end-i); }
    bool isEmpty() const { return empty(); }
    int lastIndexOf(char c) const { return int(rfind(c)); }
};
#define FILE_READ "r"
#define FILE_WRITE "w"
#define logWarnf(...) ((void)0)
#define logErrorf(...) ((void)0)
#define logDebugf(...) ((void)0)
void esp_task_wdt_reset() {}
void vTaskDelay(unsigned) {}
bool isStorageModeSdCard() { return true; }
bool lockPendingDirRenameAttempt() { return true; }
void uploadQueue_unlockPendingDir() {}
bool storage_ensureDirectoryPath(const char*) { return true; }
constexpr char kUploadListFileName[] = "upload_list";
constexpr char kUploadListIndexFileName[] = "upload_list.idx";
constexpr size_t kMaxUploadPathLength = 128;
namespace sd_bus {
    std::map<String,String> files;
    bool failRename=false, failIndexWrite=false, failMarkerWrite=false;
    String inaccessible;
    size_t listReads=0;
    bool exists(String p) { return files.count(p); }
    enum class PathStatus { Present, Missing, Error };
    PathStatus pathStatus(const char* p) {
        if (inaccessible == p) return PathStatus::Error;
        return exists(p) ? PathStatus::Present : PathStatus::Missing;
    }
    bool remove(String p) { return files.erase(p); }
    bool rename(String a,String b) {
        if (failRename || exists(b) || !exists(a)) return false;
        files[b]=files[a]; files.erase(a); return true;
    }
    struct SdFile {
        String path;
        size_t pos=0;
        explicit operator bool() const { return exists(path); }
        size_t size() { return files.at(path).size(); }
        bool seek(size_t i) { if (!*this || i>size()) return false; pos=i; return true; }
        size_t read(uint8_t* p,size_t n) {
            if (!*this || pos>size()) return 0;
            if (path.size()>=11 && path.substr(path.size()-11)=="upload_list") ++listReads;
            size_t k=std::min(n,size()-pos);
            memcpy(p,files.at(path).data()+pos,k); pos+=k; return k;
        }
        size_t write(const uint8_t* p,size_t n) {
            if (!*this || (failMarkerWrite && n==1 && p[0]=='!')) return 0;
            files[path].replace(pos,n,reinterpret_cast<const char*>(p),n); pos+=n; return n;
        }
        size_t write(uint8_t c) { return write(&c,1); }
        void flush() {}
        void close() {}
    };
    SdFile open(String p,String mode) {
        if (mode=="w") {
            if (failIndexWrite) return {};
            files[p].clear();
        }
        return {p};
    }
}
'''
code += part("static std::atomic<size_t> g_pendingUploadCount", "// Startup recovery only")
code += part("static void copyBasenameFromFullPath", "static bool listPathForPendingWav")
code += part("static bool pendingFullPathFromBasename", "static bool uploadList_appendBasename")
code += part("static bool uploadList_writeIndex(const char* dayDir, uint32_t offset);", "static void uploadList_seedDayFromWavs")
code += part("static String pickNextFromDayList", "// A move retains one pending recording.")
code += part("static String moveFileToInbox", "bool uploadQueue_markUploadedWithRecord")
code += r'''
using namespace sd_bus;
const String day="/pending/2026/12/18";
const String list=day+"/upload_list", idx=day+"/upload_list.idx";
const String a="2026-12-18-10-00-00.wav", b="2026-12-18-10-00-30.wav", c="2026-12-18-10-01-00.wav";
String path(String name) { return day+"/"+name; }
String archive(String name) { return String("/inbox/2026/12/18/")+name; }
String row(String name) { return name+"\r\n"; }
void reset() {
    files.clear(); g_pendingUploadCount=0; g_clockOffset=kNoOffset;
    failRename=failIndexWrite=failMarkerWrite=false; inaccessible.clear(); listReads=0;
}
void add(String name) { files[list]+=row(name); files[path(name)]="WAV"; ++g_pendingUploadCount; }
uint32_t cursor(bool migrate=false) {
    auto file=open(list,FILE_READ);
    return uploadList_readIndex(day.c_str(),file,migrate);
}
String next(const char* skip=nullptr) { return pickNextFromDayList(day.c_str(),skip); }
int main() {
    reset();
    for (unsigned i=0;i<10000;++i) files[list]+=row("2026-12-18-00-00-00_"+std::to_string(i)+".wav");
    const uint32_t oldEnd=files[list].size();
    files[idx]="10000\n";
    add(a); add(b); add(c);
    assert(cursor(true)==oldEnd && files[idx].find("B1:")==0);
    listReads=0;
    assert(next()==path(a) && listReads<=3);
    const size_t selectionReads=listReads;
    listReads=0;
    assert(uploadQueue_markUploaded(path(a).c_str()));
    assert(listReads<=4 && files.count(archive(a)) && !files.count(path(a)));
    const size_t completionReads=listReads;
    const auto afterA=cursor();
    assert(afterA==oldEnd+row(a).size() && g_pendingUploadCount==2);
    // A failed earlier entry must survive a later successful upload.
    assert(next(path(b).c_str())==path(c));
    assert(uploadQueue_markUploaded(path(c).c_str()));
    assert(cursor()==afterA && next()==path(b) && g_pendingUploadCount==1);
    failRename=true;
    assert(!uploadQueue_markUploaded(path(b).c_str()));
    assert(files[path(b)]=="WAV" && g_pendingUploadCount==1);
    failRename=false;
    assert(uploadQueue_markUploaded(path(b).c_str()) && next().empty());
    assert(g_pendingUploadCount==0);
    printf("10,000-entry legacy cursor: selection %zu list reads, completion %zu list reads\n",selectionReads,completionReads);

    reset(); add(a); add(b);
    files[idx]="B1:5:4294967290\n"; // valid complement, invalid row boundary
    assert(cursor()==0 && next()==path(a));
    files[idx]="B1:999999:0\n"; // corrupt complement
    assert(cursor()==0 && next()==path(a));
    inaccessible=path(a);
    assert(next().empty() && g_pendingUploadCount==2 && cursor()==0);
    inaccessible.clear();
    // A destination collision must never delete the source.
    files[archive(a)]="DIFFERENT WAV";
    assert(!uploadQueue_markUploaded(path(a).c_str()) && files[path(a)]=="WAV");
    assert(files[archive(a)]=="DIFFERENT WAV" && g_pendingUploadCount==2);
    files.erase(archive(a));
    failIndexWrite=true;
    assert(uploadQueue_markUploaded(path(a).c_str()));
    assert(files[list][0]=='!' && next()==path(b) && g_pendingUploadCount==1);
    failIndexWrite=false;
    assert(uploadQueue_markUploaded(path(b).c_str()) && g_pendingUploadCount==0);

    reset(); add(a); add(b);
    // Power loss after rename, before completion marker: repair only when
    // the pending path is explicitly missing and the archive exists.
    assert(rename(path(a),archive(a)));
    inaccessible=path(a);
    assert(next().empty() && g_pendingUploadCount==2 && files[list][0]!='!');
    inaccessible.clear();
    assert(next()==path(b) && g_pendingUploadCount==1 && files[list][0]=='!');
    failMarkerWrite=true;
    assert(!uploadQueue_markUploaded(path(b).c_str()));
    assert(files.count(archive(b)) && !files.count(path(b)) && g_pendingUploadCount==1);
    failMarkerWrite=false;
    assert(next().empty() && g_pendingUploadCount==0);

    reset(); add(a); add(b);
    files.erase(path(a)); // not archived: absence alone cannot retire the entry
    assert(next()==path(b) && g_pendingUploadCount==2 && files[list][0]!='!');
    assert(uploadQueue_markUploaded(path(b).c_str()) && cursor()==0 && g_pendingUploadCount==1);
    files[path(a)]="WAV";
    assert(next()==path(a));

    reset();
    String fallbackList=String(kFallbackDir)+"/upload_list";
    String older="1970-01-01-00-00-00_1000.wav", current="1970-01-01-00-00-00_2000.wav";
    String oldPath=String(kFallbackDir)+"/"+older, currentPath=String(kFallbackDir)+"/"+current;
    files[fallbackList]=row(older)+row(current); files[oldPath]="WAV"; files[currentPath]="WAV";
    g_pendingUploadCount=2; g_clockOffset=row(older).size();
    assert(pickNextFromDayList(kFallbackDir,nullptr)==oldPath);
    assert(pickNextFromDayList(kFallbackDir,oldPath.c_str()).empty());
    assert(uploadQueue_markUploaded(oldPath.c_str()));
    assert(pickNextFromDayList(kFallbackDir,nullptr).empty() && files.count(currentPath));
    g_clockOffset=kNoOffset;
    assert(pickNextFromDayList(kFallbackDir,nullptr)==currentPath);
    puts("PASS: migration, bounded steady-state reads, skip/retry, corrupt cursor, SD error, archive collision, failed cursor/marker writes, fallback clock boundary");
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "upload_list_cursor"
    subprocess.run(["c++", "-std=c++17", "-O2", "-x", "c++", "-", "-o", exe],
                   input=code, text=True, check=True)
    subprocess.run([exe], check=True)
