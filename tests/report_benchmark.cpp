// Build with -O2 -std=c++17 -DMOUSE_MIXER_TEST_STUBS -I. -Itests
// and mouse_mixer.cpp -pthread. No USB device or network is used.
#include "mixer_test_stubs.h"
#include "mouse_mixer.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <type_traits>
#include <vector>

void capture_report(unsigned, unsigned, const void*, unsigned) {}

static void run(unsigned depth) {
    const uint8_t descriptor[] = {
        0x05,1,0x09,2,0xa1,1,0x85,2,0x09,1,0xa1,0,
        0x05,9,0x19,1,0x29,5,0x15,0,0x25,1,0x75,1,0x95,5,0x81,2,
        0x75,3,0x95,1,0x81,1,0x05,1,0x09,0x30,0x09,0x31,
        0x16,0,0x80,0x26,0xff,0x7f,0x75,16,0x95,2,0x81,6,
        0x09,0x38,0x15,0x81,0x25,0x7f,0x75,8,0x95,1,0x81,6,0xc0,0xc0
    };
    thread_info info{};
    std::remove_pointer_t<decltype(info.data_queue)> queue;
    std::mutex mutex;
    std::condition_variable cond;
    std::atomic<bool> pending{false};
    info.ep_num=1;
    info.endpoint.bEndpointAddress=0x81;
    info.data_queue=&queue;
    info.data_mutex=&mutex;
    info.data_cond=&cond;
    info.mouse_poll_interval_us=125;
    info.mouse_synthetic_pending=&pending;
    learn_mouse_descriptor(7,descriptor,sizeof descriptor);
    register_mouse_endpoint(&info,7);
    using clock=std::chrono::steady_clock;
    std::vector<double> timings;
    constexpr unsigned block=2048;
    for(int pass=-8;pass<100;++pass) {
        const auto start=clock::now();
        for(unsigned i=0;i<block;i+=depth) {
            for(unsigned j=i;j<i+depth;++j) {
                usb_raw_transfer_io io{};
                io.inner.ep=1;
                io.inner.length=7;
                io.data[0]=2;
                io.data[1]=char(j&31);
                io.data[2]=char(j);
                io.data[3]=char(j>>8);
                io.data[4]=char(~j);
                io.data[5]=char((~j)>>8);
                io.data[6]=char(int(j%201)-100);
                queue_physical_mouse_report(0x81,io);
                std::lock_guard<std::mutex> lock(mutex);
                queue.push_back(io);
            }
            for(unsigned j=i;j<i+depth;++j) {
                usb_raw_transfer_io out{};
                if(!take_mouse_report(0x81,out) || !out.mouse_physical_match ||
                   out.physical_x!=int(j) || out.physical_y!=-1-int(j) ||
                   out.physical_wheel!=int(j%201)-100 || out.physical_buttons!=(j&31) ||
                   out.inner.length!=7 || out.data[0]!=2 || uint8_t(out.data[1])!=(j&31) ||
                   uint8_t(out.data[2])!=uint8_t(j) || uint8_t(out.data[3])!=uint8_t(j>>8) ||
                   uint8_t(out.data[4])!=uint8_t(~j) || uint8_t(out.data[5])!=uint8_t((~j)>>8) ||
                   int8_t(out.data[6])!=int(j%201)-100)
                    throw std::runtime_error("report mismatch");
                notify_mouse_report_written(0x81,out,true);
            }
        }
        const auto ns=std::chrono::duration<double,std::nano>(clock::now()-start).count();
        if(pass>=0) timings.push_back(ns/block);
    }
    unregister_mouse_endpoint(&info);
    std::sort(timings.begin(),timings.end());
    std::printf("%u,%.1f,%.1f\n",depth,timings[50],timings[94]);
}

int main() {
    std::puts("depth,median_ns_per_report,p95_block_ns_per_report");
    for(unsigned depth:{1,8,32}) run(depth);
}
