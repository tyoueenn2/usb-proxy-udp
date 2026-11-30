#include "usb_capture.h"
#include <jsoncpp/json/json.h>
#include <cstdio>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <chrono>
#include <atomic>
#include <unistd.h>

namespace {
const auto close_file = [](FILE* file) { std::fclose(file); };
std::unique_ptr<FILE, decltype(close_file)> output(nullptr, close_file);
std::mutex mutex;
std::atomic<bool> enabled{false};
Json::Value pending;
auto started=std::chrono::steady_clock::now();
void write(Json::Value record) {
    record["us"]=Json::UInt64(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now()-started).count());
    Json::StreamWriterBuilder builder;builder["indentation"]="";
    auto line = Json::writeString(builder,record);
    line += '\n';
    if (std::fwrite(line.data(), 1, line.size(), output.get()) != line.size() ||
        std::fflush(output.get()) != 0) {
        enabled = false;
        output.reset();
        std::fprintf(stderr, "USB capture write failed; recording stopped\n");
    }
}
std::string hex(const void* data,unsigned size) {
    const auto* bytes=static_cast<const uint8_t*>(data);std::string text;
    const char* digits="0123456789abcdef";
    for(unsigned i=0;i<size;++i){text+=digits[bytes[i]>>4];text+=digits[bytes[i]&15];}
    return text;
}
}
bool capture_open(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex);
    if(enabled)return false;
    // Claim the path atomically, including when another proxy is recording.
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0) return false;
    output.reset(fdopen(fd, "w"));
    if (!output) {
        close(fd);
        return false;
    }
    pending = Json::Value();
    started=std::chrono::steady_clock::now();enabled=true;
    Json::Value record;record["kind"]="format";record["version"]=1;write(record);return bool(output);
}
void capture_close() {
    std::lock_guard<std::mutex> lock(mutex);enabled=false;output.reset();pending=Json::Value();
}
void capture_speed(int speed) {
    if(!enabled)return;
    std::lock_guard<std::mutex> lock(mutex);
    if(!enabled)return;
    Json::Value record;record["kind"]="speed";record["value"]=speed;write(record);
}
void capture_event(unsigned type,const CaptureSetup* request) {
    if(!enabled)return;
    std::lock_guard<std::mutex> lock(mutex);
    if(!enabled)return;
    Json::Value record;record["kind"]="event";record["type"]=type;
    pending=Json::Value();
    if(request) {
        pending["type"]=request->type;pending["request"]=request->request;
        pending["value"]=request->value;pending["index"]=request->index;pending["length"]=request->length;
        record["setup"]=pending;
    }
    write(record);
}
void capture_reply(const char* status,const void* data,unsigned size) {
    if(!enabled)return;
    std::lock_guard<std::mutex> lock(mutex);
    if(!enabled||pending.isNull())return;
    Json::Value record;record["kind"]="control";record["setup"]=pending;
    record["status"]=status;record["data"]=hex(data,size);write(record);pending=Json::Value();
}
void capture_report(unsigned endpoint,unsigned interface_number,const void* data,unsigned size) {
    if(!enabled)return;
    std::lock_guard<std::mutex> lock(mutex);
    if(!enabled)return;
    Json::Value record;record["kind"]="mouse_report";record["endpoint"]=endpoint;
    record["interface"]=interface_number;record["data"]=hex(data,size);write(record);
}
