#!/usr/bin/env python3
"""Compile the actual daily-log implementation with host mocks; no ESP32 required."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'src/network.cpp').read_text()
start = source.index('namespace {\nconstexpr uint32_t kLogDaySeconds')
end = source.index('void network_serviceDailyLogs()', start)
brace = source.index('{', end)
depth = 1
end = brace + 1
# The scheduler's only brace-containing literals are absent; balance the body.
while depth:
    depth += (source[end] == '{') - (source[end] == '}')
    end += 1
implementation = source[start:end]

mock = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iostream>
#include <map>
#include <string>
#include <vector>
using namespace std;
struct String {
    string s;
    String() = default;
    String(const char *p):s(p){}
    String(const string &p):s(p){}
    String(unsigned long n):s(to_string(n)){}
    const char *c_str() const {return s.c_str();}
    size_t length() const {return s.size();}
    int lastIndexOf(char ch) const {auto n=s.rfind(ch);return n==string::npos?-1:int(n);}
    String substring(size_t n) const {return s.substr(n);}
    void replace(const char *a,const char *b){size_t n=0;while((n=s.find(a,n))!=string::npos){s.replace(n,strlen(a),b);n+=strlen(b);}}
    String &operator+=(const String &x){s+=x.s;return *this;}
    friend String operator+(const String &a,const String &b){return a.s+b.s;}
};
static unsigned long tick=10000;
static time_t epoch=20800LL*86400;
static unsigned long millis(){return tick;}
static void delay(unsigned long ms){tick+=ms;}
static time_t fake_time(time_t *out){if(out)*out=epoch;return epoch;}
#define time fake_time
static void esp_task_wdt_reset(){}
static String device("A0A3B3ED0FC0");
static const String &getDeviceId(){return device;}
static String getSessionId(){return "123";}
static String getFormattedTimeWithTimezone(){return "00:00:00";}
static bool online=true, token=true, sd=true, paused=false, valid=true, eligible=true, rotation=true, memory=true;
static size_t audioPending=0, psramPending=0, eventPending=0;
struct Clock { bool timeIsValid(){return valid;} } clockMock;
static Clock &timeKeeper(){return clockMock;}
static bool isEpochValid(time_t t){return t>1000000000;}
static bool isWiFiConnected(){return online;}
struct WiFiMock { bool isConnected(){return online;} } WiFi;
static bool hasApiAuthToken(){return token;}
static bool isStorageModeSdCard(){return sd;}
static bool networkHandler_isUploadPaused(){return paused;}
static bool network_canUploadAudio(){return eligible;}
static size_t uploadQueue_getPendingCount(){return audioPending;}
static size_t psramQueue_getPendingCount(){return psramPending;}
using QueueHandle_t=void*;
static std::atomic<QueueHandle_t> eventQueue{reinterpret_cast<void*>(1)};
static size_t uxQueueMessagesWaiting(QueueHandle_t){return eventPending;}
#define MALLOC_CAP_DMA 1
#define MALLOC_CAP_INTERNAL 2
#define MALLOC_CAP_8BIT 4
static size_t heap_caps_get_free_size(int){return memory?65536:1000;}
static size_t heap_caps_get_largest_free_block(int){return memory?4096:512;}
static bool mutexAvailable=true, locked=false;
static void *uploadMutex=reinterpret_cast<void*>(1);
#define pdMS_TO_TICKS(x) (x)
#define pdTRUE 1
static int xSemaphoreTake(void*,unsigned long){if(!mutexAvailable||locked)return 0;locked=true;return 1;}
static void xSemaphoreGive(void*){assert(locked);locked=false;}
static void ensureUploadResources(){}
static void ensureApiEndpoints(){}
#define SD_BUS_LOCK_TIMEOUT_MS 500UL
#define FILE_READ "r"
#define DEFAULT_LOG_UPLOAD_PATH "/api/v1/upload/logs"
#define DEFAULT_EVENT_PATH "/api/v1/events"
static size_t dataSize=4500;
static int probes=0, opens=0, closes=0, reads=0, connects=0;
static bool sdReadError=false, shortReads=false, openError=false, sdGuardError=false, tcpWriteError=false;
static vector<size_t> offsets;
static string response="HTTP/1.1 200 OK\r\n\r\n",wire;
static string bootstrapResponse="HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n{\"token\":\"alternate-only\",\"settings\":{\"ignored\":true}}";
static vector<string> wires, directHosts;
static int authHeaderCalls=0, directConnects=0;
static bool expectBootstrap=true, failDirect=false;
static map<string,int> pathLookup;
static vector<string> paths;
namespace sd_bus {
    enum class PathStatus {Present,Missing,Error};
    static PathStatus pathState=PathStatus::Present;
    struct Guard { explicit Guard(unsigned long){} bool locked(){return !sdGuardError;} };
    struct SdFile {
        bool ok=false;
        explicit operator bool() const{return ok;}
        size_t size(){return dataSize;}
        void close(){assert(ok);ok=false;++closes;}
    };
    static SdFile open(const String&,const char*){++opens;return SdFile{!openError};}
    static PathStatus pathStatus(const char *path){++probes;paths.push_back(path);if(!pathLookup.empty()){auto it=pathLookup.find(path);return it==pathLookup.end()?PathStatus::Missing:static_cast<PathStatus>(it->second);}return pathState;}
}
struct WiFiClient {
    size_t pos=0;
    string payload;
    int fd(){return 1;}
    int available(){return pos<payload.size();}
    bool connected(){return available();}
    int read(){return available()?payload[pos++]:-1;}
};
static bool connectWiFiClientWithRetry(WiFiClient &client,const char*,uint16_t,const char*,int,int){++connects;wire.clear();client.payload=response;return true;}
static int connectApiSocket(WiFiClient &client,const char *host,uint16_t port,unsigned long,const char*&){
    ++directConnects;directHosts.push_back(host);assert(port==4000);wire.clear();
    if(failDirect)return -1;
    client.payload=expectBootstrap?bootstrapResponse:response;expectBootstrap=false;return 0;
}
static void dropUploadClient(WiFiClient*){wires.push_back(wire);}
static String getUserAgentString(){return "test";}
static String getApiAuthorizationHeader(){++authHeaderCalls;return "Authorization: Bearer test\r\n";}
static unsigned long uploadBodyTimeoutMs(size_t){return 90000;}
struct SocketWriteDeadline {};
static uint8_t uploadBuffer[1024];
static bool writeAudioUploadBuffer(int,const void *p,size_t n,unsigned long,unsigned long,SocketWriteDeadline&){if(tcpWriteError)return false;wire.append(static_cast<const char*>(p),n);return true;}
static const char *readAudioUploadChunk(sd_bus::SdFile&,const char*,size_t offset,uint8_t *p,size_t want,unsigned long,unsigned long,size_t &got){
    ++reads;offsets.push_back(offset);
    if(sdReadError&&offset>=1024)return "sd_read_failed";
    got=shortReads?min<size_t>(want,257):want;
    memset(p,'x',got);return nullptr;
}
static constexpr size_t kApiEndpointCount=4;
struct ApiEndpointState {bool dead=false;const char *host="test";};
static ApiEndpointState apiEndpointStates[4];
struct {struct {bool enabled[4]={true,false,false,false}; const char *apiHosts[4]={"normal","oregon","virginia","alternate"};} upload;} appSettings;
static uint16_t getUploadPort(size_t){return 4000;}
static bool network_isCircuitBreakerOpen(size_t){return false;}
static void getHealthyEndpointIndices(size_t *out,size_t,size_t &count){out[0]=0;count=1;}
static bool logger_prepareClosedLog(const char*){return rotation;}
struct Preferences {};
namespace NvsNamespace {constexpr const char *LOGS="logs";}
enum class NvsResult {SUCCESS,ERROR_KEY_NOT_FOUND,ERROR_WRITE_FAILED};
static uint32_t stored=0;
static bool nvsWriteFail=false;
static int nvsReads=0,nvsWrites=0;
static bool nvs_openNamespace(const char*,bool,Preferences&){return true;}
static NvsResult nvs_readUInt(Preferences&,const char*,uint32_t def,uint32_t &out){++nvsReads;out=stored?stored:def;return stored?NvsResult::SUCCESS:NvsResult::ERROR_KEY_NOT_FOUND;}
static NvsResult nvs_writeUInt(Preferences&,const char*,uint32_t d){++nvsWrites;if(nvsWriteFail)return NvsResult::ERROR_WRITE_FAILED;stored=d;return NvsResult::SUCCESS;}
static void nvs_closeNamespace(Preferences&){}
// ArduinoJson API stub: exercise transfer and token routing with canned JSON
// responses. This is not a test of ArduinoJson's production JSON parser.
struct Value {
    const char *value=nullptr;
    template<class T> Value& operator=(const T&){return *this;}
    const char *operator|(const char *fallback) const{return value?value:fallback;}
};
template<size_t N> struct StaticJsonDocument {
    string tokenValue, newTokenValue;
    Value operator[](const char *key){
        string k(key);
        if(k=="token"&&!tokenValue.empty())return {tokenValue.c_str()};
        if(k=="new_token"&&!newTokenValue.empty())return {newTokenValue.c_str()};
        return {};
    }
};
namespace DeserializationOption {template<class T> int Filter(T&){return 0;}}
template<size_t N> static bool deserializeJson(StaticJsonDocument<N> &doc,char *data,size_t n,int){
    string body(data,n);
    if(body.empty()||body.front()!='{'||body.back()!='}')return true;
    auto get=[&](const string &key){
        auto pos=body.find("\""+key+"\":\"");
        if(pos==string::npos)return string();
        pos+=key.size()+4;auto end=body.find('"',pos);
        return end==string::npos?string():body.substr(pos,end-pos);
    };
    doc.tokenValue=get("token");doc.newTokenValue=get("new_token");return false;
}
template<class T> static void serializeJson(const T&,String&){}
static void serialWriteJsonAtomic(const String&){}
'''
main = r'''
#undef time
int main(int argc,char **argv){
    assert(argc==2);
    string c=argv[1];
    const uint32_t today=20800;
    const uint32_t slot=432;
    if(c=="dates"){
        assert(dailyLogOffsetSeconds("A0A3B3ED0FC0")==432);
        assert(dailyLogOffsetSeconds("38182B724C9C")==1612);
        assert(dailyLogOffsetSeconds("E08CFE6425E8")==2504);
        assert(dailyLogOffsetSeconds("E08CFE642AD8")==168);
        assert(dailyLogOffsetSeconds("E08CFE642038")==1048);
        assert(dailyLogOffsetSeconds("E08CFE643B20")==736);
        char p[64];
        assert(dailyLogPath(19722,p,sizeof p)); // 2023-12-31
        assert(string(p)=="/logs/2023/12/2023-12-31-LOG.txt");
        assert(dailyLogPath(19723,p,sizeof p));
        assert(string(p)=="/logs/2024/01/2024-01-01-LOG.txt");
        assert(!dailyLogPath(19723,p,4));
    } else if(c=="transfer"||c=="partial"||c=="sd_error"||c=="http_error"||c=="bad_status"||c=="tcp_error"||c=="empty"||c=="busy"){
        shortReads=c=="partial";
        sdReadError=c=="sd_error";
        tcpWriteError=c=="tcp_error";
        if(c=="http_error")response="HTTP/1.1 500 Error\r\n";
        if(c=="bad_status")response="NOTHTTP 200 OK\r\n";
        if(c=="empty")dataSize=0;
        if(c=="busy")mutexAvailable=false;
        LogUploadResult result;
        bool ok=uploadLogFileImpl(String("/logs/2026/12/2026-12-20-LOG.txt"),true,result);
        assert(ok==(c=="transfer"||c=="partial"||c=="empty"));
        assert(!network_isLogUploading()&&!locked);
        if(c=="busy"){assert(opens==0&&connects==0);return 0;}
        assert(opens==1&&closes==1);
        if(ok){
            assert(result.size==dataSize&&result.status==200);
            assert(wire.find("POST /api/v1/upload/logs HTTP/1.1\r\n")==0);
            assert(wire.find("filename=\"2026-12-20.LOG\"")!=string::npos);
            size_t sep=wire.find("\r\n\r\n");
            size_t cl=wire.find("Content-Length: ");
            assert(cl!=string::npos&&stoul(wire.substr(cl+16))==wire.size()-sep-4);
            assert(wire.find(string(dataSize,'x')+"\r\n------BoondockBoundary--\r\n")!=string::npos);
            if(c=="transfer")assert((offsets==vector<size_t>{0,1024,2048,3072,4096}));
        }
        if(c=="sd_error"||c=="tcp_error")assert(wire.find("\r\n------BoondockBoundary--\r\n")==string::npos);
    } else if(c=="manual_dates"){
        ManualLogJob j;uint32_t day=0;
        assert(parseLogDate("2024-02-29",day));assert(day==19782);
        assert(!parseLogDate("2026-02-29",day));assert(!parseLogDate("2026-04-31",day));
        assert(!parseLogDate("2026-01-00",day));assert(!parseLogDate("2026-13-01",day));
        assert(!parseLogDate("2026-1-01",day));assert(!parseLogDate("2026-01-01x",day));
        assert(!parseManualLogArgs("YESTERDAY 3",today,j)&&j.next==today-1&&j.endpoint==3);
        j=ManualLogJob{};assert(!parseManualLogArgs("3",today,j)&&j.next==today&&j.endpoint==3);
        j=ManualLogJob{};assert(!parseManualLogArgs("all 2",today,j)&&j.next==18628&&j.end==today&&j.all);
        j=ManualLogJob{};assert(!parseManualLogArgs("",today,j)&&j.next==today&&j.endpoint==-1);
        for(const char *bad:{"yesterday 4","all 10","today 3 extra","2099-01-01","../x","2020-12-31","yesterday -1"}){
            j=ManualLogJob{};assert(parseManualLogArgs(bad,today,j));
        }
    } else if(c=="manual_default"||c=="manual_alt"||c=="manual_auth_error"||c=="manual_large"||c=="manual_bad_token"||c=="manual_connect"||c=="manual_missing"||c=="manual_busy"||c=="manual_all"){
        stored=today-2;
        if(c=="manual_all")epoch=18629LL*86400;
        if(c=="manual_auth_error")bootstrapResponse="HTTP/1.1 403 Forbidden\r\n\r\n{}";
        if(c=="manual_large")bootstrapResponse="HTTP/1.1 200 OK\r\n\r\n"+string(1025,'x');
        if(c=="manual_bad_token")bootstrapResponse="HTTP/1.1 200 OK\r\n\r\n{\"token\":\"bad token\"}";
        if(c=="manual_connect")failDirect=true;
        if(c=="manual_missing")sd_bus::pathState=sd_bus::PathStatus::Missing;
        if(c=="manual_all"){
            pathLookup["/logs/2021/01"]=0;
            pathLookup["/logs/2021/01/2021-01-01-LOG.txt"]=0;
            pathLookup["/logs/2021/01/2021-01-02-LOG.txt"]=0;
        }
        const bool alternate=c!="manual_default";
        if(alternate){token=false;eligible=false;eventPending=1;apiEndpointStates[3].dead=true;}
        assert(!network_queueLogUpload(c=="manual_all"?"all 3":alternate?"yesterday 3":"yesterday"));
        assert(network_queueLogUpload("today"));
        if(c=="manual_busy"){
            audioPending=1;assert(network_serviceManualLogs()&&connects==0&&directConnects==0&&probes==0);
            audioPending=0;memory=false;tick+=500;assert(network_serviceManualLogs()&&probes==0);
            memory=true;tick+=500;
        }
        for(int i=0;i<12 && g_manualLogState.load()!=ManualLogState::Idle;++i){tick+=500;network_serviceManualLogs();}
        assert(g_manualLogState.load()==ManualLogState::Idle&&!network_isLogUploading()&&!locked);
        assert(g_manualLogTarget.token.length()==0 && g_manualLogTarget.host.length()==0);
        assert(stored==today-2&&nvsWrites==0);
        if(c=="manual_default"){
            assert(connects==1&&directConnects==0&&authHeaderCalls==1);
            assert(wire.find("Authorization: Bearer test\r\n")!=string::npos);
            assert(g_manualLogJob.uploaded==1);
        }else if(c=="manual_alt"||c=="manual_busy"||c=="manual_all"){
            const int files=c=="manual_all"?2:1;
            assert(connects==0&&directConnects==files+1&&authHeaderCalls==0);
            assert(g_manualLogJob.uploaded==static_cast<uint32_t>(files));
            assert(wires[0].find("POST /api/v1/events HTTP/1.0\r\n")==0);
            assert(wires[0].find("Authorization:")==string::npos);
            for(int i=1;i<=files;++i){assert(wires[i].find("POST /api/v1/upload/logs HTTP/1.1\r\n")==0);assert(wires[i].find("Authorization: Bearer alternate-only\r\n")!=string::npos);}
            for(const auto &host:directHosts)assert(host=="alternate");
            assert(!token&&!eligible&&apiEndpointStates[3].dead&&!appSettings.upload.enabled[3]);
        }else{
            assert(g_manualLogJob.uploaded==0&&authHeaderCalls==0&&connects==0);
            assert(directConnects==(c=="manual_missing"?0:1));
        }
    } else {
        stored=today-2;
        epoch=static_cast<time_t>(today)*86400+slot-1;
        network_serviceDailyLogs();assert(probes==0&&nvsReads==0);
        epoch+=1;tick+=15000;
        if(c=="offline")online=false;
        if(c=="audio")audioPending=1;
        if(c=="events")eventPending=1;
        if(c=="memory")memory=false;
        if(c=="already")stored=today-1;
        if(c=="missing")sd_bus::pathState=sd_bus::PathStatus::Missing;
        if(c=="path_error")sd_bus::pathState=sd_bus::PathStatus::Error;
        if(c=="rotation")rotation=false;
        if(c=="nvs_retry")nvsWriteFail=true;
        if(c=="upload_retry")response="HTTP/1.1 503 Error\r\n";
        if(c=="discovery"){stored=0;sd_bus::pathState=sd_bus::PathStatus::Missing;}
        network_serviceDailyLogs();
        if(c=="offline"||c=="audio"||c=="events"||c=="memory"||c=="already"){
            assert(probes==0&&connects==0);return 0;
        }
        assert(probes==1);
        if(c=="missing"){assert(stored==today-1&&connects==0);return 0;}
        if(c=="path_error"||c=="rotation"){assert(stored==today-2&&connects==0);return 0;}
        if(c=="discovery"){assert(stored==today-30&&connects==0);return 0;}
        assert(connects==1);
        if(c=="nvs_retry"||c=="upload_retry"){
            assert(stored==today-2);
            tick+=15000;network_serviceDailyLogs();assert(connects==1);
            tick+=360000;nvsWriteFail=false;response="HTTP/1.1 200 OK\r\n";
            network_serviceDailyLogs();assert(stored==today-1);
            assert(connects==(c=="nvs_retry"?1:2));
        } else assert(stored==today-1);
        tick+=360000;network_serviceDailyLogs();assert(stored==today-1);
        assert(probes==(c=="upload_retry"?2:1));
        // Following midnight: previous day is eligible only at its MAC slot.
        epoch=(static_cast<time_t>(today)+1)*86400+slot-1;tick+=15000;
        int before=connects;network_serviceDailyLogs();assert(connects==before);
        epoch+=1;tick+=15000;network_serviceDailyLogs();assert(connects==before+1&&stored==today);
    }
    return 0;
}
'''

cases = ('dates transfer partial sd_error http_error bad_status tcp_error empty busy '
         'normal offline audio events memory already missing path_error rotation '
         'nvs_retry upload_retry discovery manual_dates manual_default manual_alt manual_auth_error '
         'manual_large manual_bad_token manual_connect manual_missing manual_busy manual_all').split()
with tempfile.TemporaryDirectory() as directory:
    cpp = Path(directory) / 'daily.cpp'
    exe = Path(directory) / 'daily'
    cpp.write_text(mock + '\n' + implementation + '\n' + main)
    subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', str(cpp), '-o', str(exe)], check=True)
    for case in cases:
        subprocess.run([str(exe), case], check=True)
print(f'PASS: {len(cases)} host cases (actual scheduler and log transfer, mocked SD/network/NVS)')
