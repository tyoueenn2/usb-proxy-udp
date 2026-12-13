#include "host-raw-gadget.h"
#include "udp_server.h"
#include "click_protocol.h"
#include "move_protocol.h"
#include <arpa/inet.h>
#include <thread>
#include <mutex>
#include <vector>
#include <array>
#include <algorithm>
#include <utility>
#include <atomic>
#include <functional>
#include <iostream>

using click_protocol::Status;
struct Written {
    uint8_t kind=0,buttons=0;int x=0,y=0;uint64_t session=0,command=0;uint32_t index=0;
    bool physical=false;
    std::chrono::steady_clock::time_point at{};
};
struct Fixture {
    TransferQueue<usb_raw_transfer_io> queue;
    std::mutex queue_mutex,written_mutex;std::condition_variable cond;
    thread_info info{};UdpServer server{19345};int fd=-1;uint32_t sequence=1;
    std::atomic<bool> stop{false},paused{false},fail_next_synthetic{false},pending{false};std::thread writer;
    std::atomic<bool> hold_release{false},release_held{false},release_gate{false};
    std::atomic<uint64_t> physical_writes{0};
    std::vector<Written> written;std::vector<click_protocol::Ack> inbox;
    Fixture() {
        info.ep_num=1;info.endpoint.bEndpointAddress=0x81;info.endpoint.bInterval=1;
        info.data_queue=&queue;info.data_mutex=&queue_mutex;info.data_cond=&cond;info.mouse_poll_interval_us=1000;
        info.mouse_synthetic_pending=&pending;set_mouse_protocol(0,true);register_mouse_endpoint(&info,0);
        queue_physical(0);usb_raw_transfer_io initial{};assert(take_mouse_report(0x81,initial));
        notify_mouse_report_written(0x81,initial,true);
        setenv("USB_PROXY_BIND","127.0.0.1",1);assert(server.start());
        fd=socket(AF_INET,SOCK_DGRAM,0);assert(fd>=0);timeval timeout{0,20000};
        setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
        sockaddr_in address{};address.sin_family=AF_INET;address.sin_port=htons(19345);
        inet_pton(AF_INET,"127.0.0.1",&address.sin_addr);
        assert(connect(fd,reinterpret_cast<sockaddr*>(&address),sizeof(address))==0);
        writer=std::thread([&]{writer_loop();});
    }
    ~Fixture() {
        server.stop();stop=true;paused=false;cond.notify_all();if(writer.joinable())writer.join();
        close(fd);unregister_mouse_endpoint(&info);
    }
    void queue_physical(uint8_t buttons,int x=0,int y=0) {
        usb_raw_transfer_io io{};io.inner.length=3;io.data[0]=buttons;io.data[1]=char(x);io.data[2]=char(y);
        queue_physical_mouse_report(0x81,io);
        {std::lock_guard<std::mutex> lock(queue_mutex);queue.push_back(io);}cond.notify_all();
    }
    usb_raw_transfer_io physical(uint8_t buttons,int x=0,int y=0) {
        auto before=physical_writes.load();queue_physical(buttons,x,y);
        assert(wait_until([&]{return physical_writes.load()>before;}));
        auto rows=since(0);auto found=std::find_if(rows.rbegin(),rows.rend(),[](const Written& row){return row.physical;});
        assert(found!=rows.rend());usb_raw_transfer_io io{};io.inner.length=3;
        io.data[0]=char(found->buttons);io.data[1]=char(found->x);io.data[2]=char(found->y);return io;
    }
    void writer_loop() {
        while(!stop) {
            if(paused){std::this_thread::sleep_for(std::chrono::milliseconds(1));continue;}
            usb_raw_transfer_io io{};
            {
                std::unique_lock<std::mutex> lock(queue_mutex);
                cond.wait_for(lock,std::chrono::milliseconds(2),[&]{return stop||(!paused&&(!queue.empty()||pending.load()));});
                if(stop)break;if(paused){continue;}lock.unlock();
                if(!take_mouse_report(0x81,io))continue;
            }
            cond.notify_all();bool ok=true;
            if(io.mouse_report_kind==REPORT_CLICK_RELEASE&&hold_release.exchange(false)) {
                release_held=true;
                while(!release_gate.load()&&!stop.load())std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if(ok&&io.mouse_report_kind&&fail_next_synthetic.exchange(false))ok=false;
            if(ok) {
                std::lock_guard<std::mutex> lock(written_mutex);
                written.push_back({io.mouse_report_kind,uint8_t(io.data[0]),int8_t(io.data[1]),int8_t(io.data[2]),
                                   io.click_session,io.click_command,io.click_index,bool(io.mouse_physical),
                                   std::chrono::steady_clock::now()});
                if(io.mouse_physical)++physical_writes;
            }
            notify_mouse_report_written(0x81,io,ok);
        }
    }
    void send_bytes(const void* bytes,size_t size){assert(send(fd,bytes,size,0)==ssize_t(size));}
    static std::array<uint8_t,16> upx_packet(uint32_t sequence,int dx=0,int dy=0,uint8_t buttons=0,
                                             int wheel=0,int pan=0) {
        uint16_t x=uint16_t(dx),y=uint16_t(dy);
        return {'U','P','X','1',uint8_t(sequence>>24),uint8_t(sequence>>16),uint8_t(sequence>>8),uint8_t(sequence),
                uint8_t(x>>8),uint8_t(x),uint8_t(y>>8),uint8_t(y),uint8_t(wheel),uint8_t(pan),buttons,0};
    }
    void send_upx(uint32_t value,int dx=0,int dy=0,uint8_t buttons=0,int wheel=0,int pan=0) {
        auto packet=upx_packet(value,dx,dy,buttons,wheel,pan);send_bytes(packet.data(),packet.size());
    }
    void upx(int dx=0,int dy=0,uint8_t buttons=0,int wheel=0,int pan=0) {
        send_upx(sequence++,dx,dy,buttons,wheel,pan);
    }
    void schedule(uint64_t session,uint64_t command,uint8_t button,uint32_t count,uint32_t press_us,uint32_t interval_us,
                  uint8_t version=click_protocol::VERSION1) {
        auto p=click_protocol::request(click_protocol::Operation::Schedule,session,command,button,count,press_us,interval_us,version);
        send_bytes(p.data(),p.size());
    }
    void release_all(uint64_t session,uint64_t command,uint8_t version=click_protocol::VERSION1) {
        auto p=click_protocol::request(click_protocol::Operation::ReleaseAll,session,command,0,0,0,0,version);
        send_bytes(p.data(),p.size());
    }
    bool receive(click_protocol::Ack* ack=nullptr,std::string* text=nullptr) {
        uint8_t bytes[256];int n=recv(fd,bytes,sizeof(bytes),0);if(n<=0)return false;
        click_protocol::Ack decoded;
        if(click_protocol::parse_ack(bytes,n,decoded)){if(ack)*ack=decoded;else inbox.push_back(decoded);return true;}
        if(text)text->assign(reinterpret_cast<char*>(bytes),n);return true;
    }
    click_protocol::Ack wait_ack(uint64_t session,uint64_t command,Status wanted,
                                 bool heartbeat=false,std::chrono::milliseconds limit=std::chrono::seconds(3)) {
        auto deadline=std::chrono::steady_clock::now()+limit;auto beat=std::chrono::steady_clock::now();
        while(std::chrono::steady_clock::now()<deadline) {
            for(auto it=inbox.begin();it!=inbox.end();++it)if(it->session==session&&it->command==command&&it->status==wanted) {
                auto result=*it;inbox.erase(it);return result;
            }
            click_protocol::Ack ack;
            if(receive(&ack,nullptr)) {
                if(ack.session==session&&ack.command==command&&ack.status==wanted)return ack;
                inbox.push_back(ack);
            }
            if(heartbeat&&std::chrono::steady_clock::now()-beat>std::chrono::milliseconds(50)){upx();beat=std::chrono::steady_clock::now();}
        }
        std::cerr<<"missing ack session="<<session<<" command="<<command<<" status="<<int(wanted)<<"\n";assert(false);return {};
    }
    std::string ascii(const std::string& command) {
        send_bytes(command.data(),command.size());auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
        while(std::chrono::steady_clock::now()<deadline) {
            uint8_t bytes[256];int n=recv(fd,bytes,sizeof(bytes),0);if(n<=0)continue;click_protocol::Ack ack;
            if(click_protocol::parse_ack(bytes,n,ack)){inbox.push_back(ack);continue;}
            return std::string(reinterpret_cast<char*>(bytes),n);
        }
        assert(false);return {};
    }
    bool wait_until(const std::function<bool()>& predicate,std::chrono::milliseconds limit=std::chrono::seconds(2)) {
        auto deadline=std::chrono::steady_clock::now()+limit;
        while(std::chrono::steady_clock::now()<deadline){if(predicate())return true;std::this_thread::sleep_for(std::chrono::milliseconds(1));}
        return predicate();
    }
    size_t written_size(){std::lock_guard<std::mutex> lock(written_mutex);return written.size();}
    std::vector<Written> since(size_t start){std::lock_guard<std::mutex> lock(written_mutex);return {written.begin()+start,written.end()};}
    void barrier(){assert(ascii("+state").rfind("state ",0)==0);}
    void wait_synthetic(unsigned value) {
        assert(wait_until([&]{auto s=ascii("+state");std::istringstream in(s);std::string tag;int physical,synthetic;
            return bool(in>>tag>>physical>>synthetic)&&unsigned(synthetic)==value;}));
    }
};

int test_client_socket(uint16_t local_port=0) {
    int fd=socket(AF_INET,SOCK_DGRAM,0);assert(fd>=0);timeval timeout{1,0};
    setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
    if(local_port) {
        int reuse=1;setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&reuse,sizeof(reuse));
        sockaddr_in local{};local.sin_family=AF_INET;local.sin_port=htons(local_port);
        inet_pton(AF_INET,"127.0.0.1",&local.sin_addr);
        assert(bind(fd,reinterpret_cast<sockaddr*>(&local),sizeof(local))==0);
    }
    sockaddr_in proxy{};proxy.sin_family=AF_INET;proxy.sin_port=htons(19345);
    inet_pton(AF_INET,"127.0.0.1",&proxy.sin_addr);
    assert(connect(fd,reinterpret_cast<sockaddr*>(&proxy),sizeof(proxy))==0);return fd;
}

uint16_t local_port(int fd) {
    sockaddr_in local{};socklen_t size=sizeof(local);
    assert(getsockname(fd,reinterpret_cast<sockaddr*>(&local),&size)==0);
    return ntohs(local.sin_port);
}

void send_upx_fd(int fd,uint32_t sequence,int dx=0,int dy=0,uint8_t buttons=0) {
    auto packet=Fixture::upx_packet(sequence,dx,dy,buttons);
    assert(send(fd,packet.data(),packet.size(),0)==ssize_t(packet.size()));
}

void delayed_upx_replay_tests() {
    Fixture f;
    f.physical(2); // Keep a physical right hold through ReleaseAll and timeout cleanup.
    f.send_upx(1,0,0,1);f.wait_synthetic(1);
    auto delayed_hold=Fixture::upx_packet(2,0,0,1);
    f.release_all(0xd001,1,click_protocol::VERSION2);
    assert(f.wait_ack(0xd001,1,Status::Accepted).version==click_protocol::VERSION2);
    assert(f.wait_ack(0xd001,1,Status::Completed).completed==0);
    f.send_upx(3);f.send_upx(4);f.send_upx(5);f.barrier();f.wait_synthetic(0);
    assert(endpoint_snapshot().physical==2);

    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    size_t start=f.written_size();f.send_bytes(delayed_hold.data(),delayed_hold.size());f.barrier();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));f.wait_synthetic(0);
    auto rows=f.since(start);
    assert(std::none_of(rows.begin(),rows.end(),[](const Written& row){return row.buttons&1;}));
    assert(endpoint_snapshot().physical==2);
    auto physical_release=f.physical(0);assert(uint8_t(physical_release.data[0])==0);

    // A delayed movement-only packet is stale after a newer snapshot and watchdog expiry.
    f.send_upx(6);auto delayed_move=Fixture::upx_packet(7,44);f.send_upx(8);f.barrier();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    start=f.written_size();f.send_bytes(delayed_move.data(),delayed_move.size());f.barrier();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));rows=f.since(start);
    assert(std::none_of(rows.begin(),rows.end(),[](const Written& row){return row.x==44;}));

    // Duplicates and reordered packets remain stale on both sides of lease expiry.
    auto current=Fixture::upx_packet(9,19),older=Fixture::upx_packet(8,18);
    start=f.written_size();f.send_bytes(current.data(),current.size());f.barrier();
    assert(f.wait_until([&]{auto current_rows=f.since(start);return std::count_if(
        current_rows.begin(),current_rows.end(),[](const Written& row){return row.x==19;})==1;}));
    f.send_bytes(current.data(),current.size());f.send_bytes(older.data(),older.size());f.barrier();
    rows=f.since(start);
    assert(std::count_if(rows.begin(),rows.end(),[](const Written& row){return row.x==19;})==1);
    assert(std::none_of(rows.begin(),rows.end(),[](const Written& row){return row.x==18;}));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    f.send_bytes(current.data(),current.size());f.send_bytes(older.data(),older.size());f.barrier();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));rows=f.since(start);
    assert(std::count_if(rows.begin(),rows.end(),[](const Written& row){return row.x==19;})==1);
    assert(std::none_of(rows.begin(),rows.end(),[](const Written& row){return row.x==18;}));

    // A malformed high sequence neither advances nor clears an existing baseline.
    auto malformed=Fixture::upx_packet(100,100);malformed[15]=1;
    f.send_bytes(malformed.data(),malformed.size());f.send_upx(10,20);f.barrier();
    assert(f.wait_until([&]{auto current_rows=f.since(start);return std::count_if(
        current_rows.begin(),current_rows.end(),[](const Written& row){return row.x==20;})==1;}));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    // A new source port establishes an independent random baseline and wraps modulo 2^32.
    int wrap=test_client_socket();start=f.written_size();
    for(const auto& item:std::array<std::pair<uint32_t,int>,4>{{
            {0xfffffffeu,11},{0xffffffffu,12},{0,13},{1,14}}}) {
        send_upx_fd(wrap,item.first,item.second);f.barrier();
        assert(f.wait_until([&]{auto current_rows=f.since(start);return std::count_if(
            current_rows.begin(),current_rows.end(),[&](const Written& row){return row.x==item.second;})==1;}));
    }
    send_upx_fd(wrap,0xffffffffu,99);f.barrier();rows=f.since(start);
    for(int x:{11,12,13,14})
        assert(std::count_if(rows.begin(),rows.end(),[&](const Written& row){return row.x==x;})==1);
    assert(std::none_of(rows.begin(),rows.end(),[](const Written& row){return row.x==99;}));
    close(wrap);std::this_thread::sleep_for(std::chrono::milliseconds(300));

    // Receiver restart on a new port accepts an unrelated initial sequence.
    int restarted=test_client_socket();constexpr uint32_t random_start=0x8badf00du;
    start=f.written_size();send_upx_fd(restarted,random_start,23);f.barrier();
    assert(f.wait_until([&]{auto current_rows=f.since(start);return std::count_if(
        current_rows.begin(),current_rows.end(),[](const Written& row){return row.x==23;})==1;}));
    rows=f.since(start);
    assert(std::count_if(rows.begin(),rows.end(),[](const Written& row){return row.x==23;})==1);

    // Reusing the same source port within retention continues its old sequence space.
    uint16_t reused_port=local_port(restarted);close(restarted);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    restarted=test_client_socket(reused_port);start=f.written_size();
    send_upx_fd(restarted,random_start-1,55);f.barrier();
    send_upx_fd(restarted,random_start+1,24);f.barrier();
    assert(f.wait_until([&]{auto current_rows=f.since(start);return std::count_if(
        current_rows.begin(),current_rows.end(),[](const Written& row){return row.x==24;})==1;}));
    rows=f.since(start);
    assert(std::none_of(rows.begin(),rows.end(),[](const Written& row){return row.x==55;}));
    assert(std::count_if(rows.begin(),rows.end(),[](const Written& row){return row.x==24;})==1);
    close(restarted);
}

click_protocol::Ack recv_ack(int fd) {
    uint8_t bytes[128];int n=recv(fd,bytes,sizeof(bytes),0);assert(n>0);
    click_protocol::Ack ack;assert(click_protocol::parse_ack(bytes,size_t(n),ack));return ack;
}
click_protocol::Ack wait_fd_ack(int fd,uint64_t session,uint64_t command,Status status) {
    auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
    while(std::chrono::steady_clock::now()<deadline) {
        uint8_t bytes[128];int n=recv(fd,bytes,sizeof(bytes),0);if(n<=0)continue;
        click_protocol::Ack ack;if(!click_protocol::parse_ack(bytes,size_t(n),ack))continue;
        if(ack.session==session&&ack.command==command&&ack.status==status)return ack;
    }
    assert(false);return {};
}

void no_endpoint_statuses() {
    UdpServer server(19346);setenv("USB_PROXY_BIND","127.0.0.1",1);assert(server.start());
    int fd=socket(AF_INET,SOCK_DGRAM,0);assert(fd>=0);timeval timeout{1,0};
    setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
    sockaddr_in address{};address.sin_family=AF_INET;address.sin_port=htons(19346);
    inet_pton(AF_INET,"127.0.0.1",&address.sin_addr);
    assert(connect(fd,reinterpret_cast<sockaddr*>(&address),sizeof(address))==0);
    auto schedule=click_protocol::request(click_protocol::Operation::Schedule,77,1,1,1,1000,0,
                                          click_protocol::VERSION2);
    assert(send(fd,schedule.data(),schedule.size(),0)==ssize_t(schedule.size()));
    auto ack=recv_ack(fd);assert(ack.status==Status::NotReady&&ack.version==2);
    auto release=click_protocol::request(click_protocol::Operation::ReleaseAll,77,2,0,0,0,0,
                                         click_protocol::VERSION2);
    assert(send(fd,release.data(),release.size(),0)==ssize_t(release.size()));
    auto first=wait_fd_ack(fd,77,2,Status::Accepted);assert(first.version==2&&first.server_epoch!=0);
    assert(send(fd,release.data(),release.size(),0)==ssize_t(release.size()));
    assert(wait_fd_ack(fd,77,2,Status::Duplicate).accepted==0);

    // A higher ID safely replaces the pending fence; delayed old IDs cannot become work again.
    auto replacement=click_protocol::request(click_protocol::Operation::ReleaseAll,77,3,0,0,0,0,
                                             click_protocol::VERSION2);
    assert(send(fd,replacement.data(),replacement.size(),0)==ssize_t(replacement.size()));
    assert(wait_fd_ack(fd,77,3,Status::Accepted).accepted==0);
    assert(wait_fd_ack(fd,77,2,Status::Cancelled).completed==0);
    assert(send(fd,release.data(),release.size(),0)==ssize_t(release.size()));
    assert(wait_fd_ack(fd,77,2,Status::Cancelled).accepted==0);
    assert(send(fd,schedule.data(),schedule.size(),0)==ssize_t(schedule.size()));
    assert(wait_fd_ack(fd,77,1,Status::StaleCommand).accepted==0);

    // Ownership timeout is cleanup activity, not cancellation of the accepted fence.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    assert(send(fd,replacement.data(),replacement.size(),0)==ssize_t(replacement.size()));
    assert(wait_fd_ack(fd,77,3,Status::Duplicate).accepted==0);

    // Readiness recovery, layout replacement and writer failures do not make
    // the accepted replacement terminal.
    TransferQueue<usb_raw_transfer_io> queue;std::mutex mutex;std::condition_variable cond;
    std::atomic<bool> pending{false};thread_info info{};info.ep_num=1;info.endpoint.bEndpointAddress=0x81;
    info.data_queue=&queue;info.data_mutex=&mutex;info.data_cond=&cond;info.mouse_poll_interval_us=1000;
    info.mouse_synthetic_pending=&pending;set_mouse_protocol(0,true);register_mouse_endpoint(&info,0);
    usb_raw_transfer_io physical{};physical.inner.length=3;
    queue_physical_mouse_report(0x81,physical);{std::lock_guard<std::mutex> lock(mutex);queue.push_back(physical);}
    cond.notify_all();auto layout_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
    while(endpoint_snapshot().synthetic_pending==0&&std::chrono::steady_clock::now()<layout_deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(endpoint_snapshot().synthetic_pending==1);set_mouse_protocol(0,true);
    usb_raw_transfer_io replacement_physical{};replacement_physical.inner.length=3;
    queue_physical_mouse_report(0x81,replacement_physical);
    {std::lock_guard<std::mutex> lock(mutex);queue.push_back(replacement_physical);}cond.notify_all();
    unsigned attempts=0;
    auto write_release=[&](bool success) {
        auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
        while(std::chrono::steady_clock::now()<deadline) {
            usb_raw_transfer_io io{};
            if(!take_mouse_report(0x81,io)){std::this_thread::sleep_for(std::chrono::milliseconds(1));continue;}
            notify_mouse_report_written(0x81,io,io.mouse_report_kind==REPORT_RELEASE_ALL?success:true);
            if(io.mouse_report_kind==REPORT_RELEASE_ALL){++attempts;return;}
        }
        assert(false);
    };
    write_release(false);std::this_thread::sleep_for(std::chrono::milliseconds(10));
    write_release(true);assert(attempts==2);
    // Treat the first Completed datagram as lost and recover it from the immutable retry.
    assert(send(fd,replacement.data(),replacement.size(),0)==ssize_t(replacement.size()));
    auto completed=wait_fd_ack(fd,77,3,Status::Completed);
    assert(completed.version==2&&completed.server_epoch==first.server_epoch);
    server.stop();unregister_mouse_endpoint(&info);close(fd);
}

void move_transaction_udp() {
    Fixture f;using namespace move_protocol;
    auto q=query(0xdad,1);f.send_bytes(q.data(),q.size());std::array<uint8_t,1024> data{};Capabilities caps;
    bool ready=false;
    for(int i=0;i<20&&!ready;++i){int n=recv(f.fd,data.data(),data.size(),0);if(n>0)ready=parse_capabilities(data.data(),size_t(n),caps);}
    assert(ready&&caps.ready&&!caps.flick()&&caps.layout&&caps.epoch&&caps.max_segments==32);
    auto wait=[&](uint64_t id,Stage stage,move_protocol::Status status){
        Ack answer;bool found=false;
        for(int i=0;i<150&&!found;++i){int n=recv(f.fd,data.data(),data.size(),0);Ack a;
            if(n>0&&parse_ack(data.data(),size_t(n),a)&&a.command==id&&a.session==0xdad&&a.stage==stage&&a.status==status){answer=a;found=true;}}
        if(!found)std::cerr<<"Missing transaction reply id="<<id<<" stage="<<int(stage)<<" status="<<int(status)<<"\n";
        assert(found);return answer;
    };
    auto send=[&](Request r){auto p=packet(r);f.send_bytes(p.data(),p.size());};
    Request r;r.session=0xdad;r.command=10;r.epoch=caps.epoch;r.generation=caps.generation;r.dx=300;r.dy=-200;r.button=1;r.press_us=1000;
    auto start=f.written_size();send(r);auto done=wait(10,Stage::Done,move_protocol::Status::Completed);
    assert(done.out_x==300&&done.return_x==-300&&!done.residual_x&&!done.residual_y&&(done.flags&6)==6);
    auto written=f.written_size();send(r);wait(10,Stage::Done,move_protocol::Status::Completed);assert(f.written_size()==written);
    auto changed=r;changed.dx=301;send(changed);wait(10,Stage::Idle,move_protocol::Status::Invalid);
    auto rows=f.since(start);int x=0,y=0,press=0,release=0;
    for(const auto& row:rows){x+=row.x;y+=row.y;press+=row.kind==REPORT_TRANSACTION_PRESS;release+=row.kind==REPORT_TRANSACTION_RELEASE;}
    assert(x==0&&y==0&&press==1&&release==1);
    f.schedule(0xdad,10,1,1,1000,0,click_protocol::VERSION2);f.wait_ack(0xdad,10,click_protocol::Status::Invalid);
    r.command=11;r.dx=20;r.dy=0;r.flags=1;send(r);wait(11,Stage::Waiting,move_protocol::Status::Active);
    r.operation=Operation::Cancel;send(r);auto cancelled=wait(11,Stage::Done,move_protocol::Status::Cancelled);
    assert(!cancelled.residual_x&&!(cancelled.flags&2));
    r.command=12;r.operation=Operation::Execute;send(r);wait(12,Stage::Waiting,move_protocol::Status::Active);
    f.release_all(0xdad,13);wait(12,Stage::Done,move_protocol::Status::Cancelled);
    f.wait_ack(0xdad,13,click_protocol::Status::Completed,true);
    r.command=9;send(r);wait(9,Stage::Idle,move_protocol::Status::Stale);
    // A held activation button is compatible with a different synthetic click.
    f.physical(2);r.command=14;r.dx=5;r.flags=0;send(r);
    wait(14,Stage::Done,move_protocol::Status::Completed);assert(f.since(0).back().buttons==2);f.physical(0);
    // Physical motion takes priority and never creates an inverse physical movement.
    r.command=15;r.flags=1;send(r);wait(15,Stage::Waiting,move_protocol::Status::Active);
    f.physical(0,3,0);auto interrupted=wait(15,Stage::Done,move_protocol::Status::Interrupted);
    assert(!(interrupted.flags&2)&&interrupted.residual_x==5);
}

void timed_flick_udp() {
    Fixture f;
    using move_protocol::Operation;
    using move_protocol::Stage;
    using MoveStatus = move_protocol::Status;
    using namespace std::chrono;
    const uint64_t session = 0xf11c;
    const auto query = move_protocol::query(session, 1, move_protocol::Feature::flick);
    f.send_bytes(query.data(), query.size());
    std::array<uint8_t, 256> data{};
    move_protocol::Capabilities caps;
    assert(f.wait_until([&] {
        const auto n = recv(f.fd, data.data(), data.size(), 0);
        return n > 0 && move_protocol::parse_capabilities(data.data(), size_t(n), caps);
    }));
    assert(caps.ready && caps.flick() && !caps.pixel_steps());

    auto request = [&](uint64_t id, bool click) {
        move_protocol::Request r;
        r.session = session;
        r.command = id;
        r.generation = caps.generation;
        r.epoch = caps.epoch;
        r.dx = 301;
        r.dy = -257;
        r.flags = move_protocol::timed_flick;
        r.button = click ? 1 : 0;
        r.duration_us = 12'000;
        r.settle_us = 0;
        r.press_us = 2'000;
        r.expires_ns = endpoint_snapshot().snapshot_ns + 100'000'000;
        return r;
    };
    auto send = [&](const move_protocol::Request& r) {
        const auto bytes = move_protocol::packet(r);
        f.send_bytes(bytes.data(), bytes.size());
    };
    auto wait = [&](uint64_t id, MoveStatus status, Stage stage) {
        move_protocol::Ack a;
        move_protocol::Ack last;
        bool found = f.wait_until([&] {
            const auto n = recv(f.fd, data.data(), data.size(), 0);
            if (n <= 0 || !move_protocol::parse_ack(data.data(), size_t(n), a) ||
                a.session != session || a.command != id)
                return false;
            last = a;
            return a.status == status && a.stage == stage;
        });
        if (!found)
            std::cerr << "Missing timed flick ACK for command " << id << ", expected "
                      << move_protocol::status_name(status) << ", last "
                      << (last.command ? move_protocol::status_name(last.status) : "none") << '\n';
        assert(found);
        return a;
    };

    std::array<std::vector<double>, 2> latency;
    for (uint64_t id = 1; id <= 24; ++id) {
        const bool click = id % 2 == 0;
        const auto r = request(id, click);
        const auto first_row = f.written_size();
        const auto sent = steady_clock::now();
        send(r);
        send(r); // Duplicate before any completion is delivered.
        const auto done = wait(id, MoveStatus::Completed, Stage::Done);
        const auto rows = f.since(first_row);
        assert(done.out_x == r.dx && done.out_y == r.dy && !(done.flags & 1));
        assert(done.residual_x == (click ? 0 : r.dx) && done.residual_y == (click ? 0 : r.dy));
        unsigned out = 0, presses = 0, releases = 0, returns = 0;
        int x = 0, y = 0;
        for (const auto& row : rows) {
            assert(row.command == id);
            if (row.kind == REPORT_TRANSACTION_OUT) {
                assert(!presses && !releases && !returns && !row.buttons);
                ++out;
            } else if (row.kind == REPORT_TRANSACTION_PRESS) {
                assert(click && x == r.dx && y == r.dy && row.buttons == 1 && !releases && !returns);
                ++presses;
            } else if (row.kind == REPORT_TRANSACTION_RELEASE) {
                assert(presses == 1 && !returns && !row.buttons);
                ++releases;
            } else {
                assert(row.kind == REPORT_TRANSACTION_RETURN && releases == 1 && !row.buttons);
                ++returns;
            }
            x += row.x;
            y += row.y;
        }
        assert(out > 1 && presses == unsigned(click) && releases == unsigned(click));
        assert(x == done.residual_x && y == done.residual_y && bool(returns) == click);
        assert(rows[out - 1].at - sent >= microseconds(r.duration_us));
        latency[click].push_back(duration<double, std::milli>(rows.back().at - sent).count());
        send(r); // Recover a completion that the client could have lost.
        wait(id, MoveStatus::Completed, Stage::Done);
        assert(f.written_size() == first_row + rows.size());
    }
    for (auto& samples : latency)
        std::sort(samples.begin(), samples.end());
    std::cout << "Simulated UDP send-to-final-writer ms, flick and click-return p50/max: "
              << latency[0][5] << '/' << latency[0].back() << ", "
              << latency[1][5] << '/' << latency[1].back() << "; zero count error\n";

    auto delayed = request(25, true);
    delayed.expires_ns = endpoint_snapshot().snapshot_ns - 1;
    const auto before = f.written_size();
    send(delayed);
    wait(25, MoveStatus::Stale, Stage::Idle);
    auto reordered = request(26, true);
    reordered.operation = Operation::Cancel;
    send(reordered);
    wait(26, MoveStatus::Cancelled, Stage::Done);
    reordered.operation = Operation::Execute;
    send(reordered);
    wait(26, MoveStatus::Cancelled, Stage::Done);
    assert(f.written_size() == before);

    auto interrupted = request(27, true);
    interrupted.duration_us = 160'000;
    send(interrupted);
    assert(f.wait_until([&] { return f.written_size() > before; }));
    auto overlapping = request(28, true);
    send(overlapping);
    wait(28, MoveStatus::Busy, Stage::Idle);
    interrupted.operation = Operation::Cancel;
    send(interrupted);
    const auto cancelled = wait(27, MoveStatus::Cancelled, Stage::Done);
    assert(cancelled.out_x > 0 && cancelled.out_x < interrupted.dx && !cancelled.residual_x &&
           !cancelled.residual_y && !(cancelled.flags & 6));

    auto lost = request(29, true);
    lost.press_us = 900'000;
    send(lost);
    wait(29, MoveStatus::Active, Stage::Hold);
    wait(29, MoveStatus::Cancelled, Stage::Done); // Controller lease expires without renewals.
    f.wait_synthetic(0);
    const auto recovered = request(30, false);
    send(recovered);
    wait(30, MoveStatus::Completed, Stage::Done);

    auto broken = request(31, true);
    broken.press_us = 80'000;
    send(broken);
    wait(31, MoveStatus::Active, Stage::Hold);
    f.fail_next_synthetic = true;
    const auto failed = wait(31, MoveStatus::WriterFailed, Stage::Done);
    assert((failed.flags & 3) == 3 && !(failed.flags & 4));
    f.wait_synthetic(0);
    // The applied buttons may read zero while the failed transaction's reset is still pending.
    f.release_all(session, 32);
    f.wait_ack(session, 32, click_protocol::Status::Completed, true);

    const auto step_query = move_protocol::query(session, 2, move_protocol::Feature::pixel_steps);
    f.send_bytes(step_query.data(), step_query.size());
    assert(f.wait_until([&] {
        const auto n = recv(f.fd, data.data(), data.size(), 0);
        return n > 0 && move_protocol::parse_capabilities(data.data(), size_t(n), caps) && caps.token == 2;
    }));
    assert(caps.ready && caps.flick() && caps.pixel_steps());

    auto stepped = request(33, true);
    stepped.dx = 17;
    stepped.dy = -8;
    stepped.step_fraction = 0x66666666; // Two fifths of the path per step.
    stepped.duration_us = 6'000;
    const auto at = f.written_size();
    send(stepped);
    send(stepped);
    const auto stepped_done = wait(33, MoveStatus::Completed, Stage::Done);
    assert(stepped_done.out_x == 17 && stepped_done.out_y == -8 && !stepped_done.residual_x &&
           !stepped_done.residual_y && stepped_done.flags == 6);
    const auto stepped_rows = f.since(at);
    const std::pair<int, int> expected[] = {{7, -3}, {7, -3}, {3, -2}};
    assert(stepped_rows.size() == 6);
    for (unsigned i = 0; i < 3; ++i) {
        const auto& report = stepped_rows[i];
        assert(report.command == 33 && report.kind == REPORT_TRANSACTION_OUT && !report.buttons);
        assert(std::make_pair(report.x, report.y) == expected[i]);
        if (i)
            assert(report.at - stepped_rows[i - 1].at >= microseconds(3'000));
    }
    assert(stepped_rows[3].kind == REPORT_TRANSACTION_PRESS && stepped_rows[3].buttons == 1);
    assert(stepped_rows[4].kind == REPORT_TRANSACTION_RELEASE && !stepped_rows[4].buttons);
    assert(stepped_rows[5].kind == REPORT_TRANSACTION_RETURN && stepped_rows[5].x == -17 &&
           stepped_rows[5].y == 8 && !stepped_rows[5].buttons);
    stepped.step_fraction += 1;
    send(stepped);
    wait(33, MoveStatus::Invalid, Stage::Idle);
    assert(f.written_size() == at + stepped_rows.size());

    auto fine = request(34, false);
    fine.dx = 70;
    fine.dy = 0;
    fine.duration_us = 0;
    fine.step_fraction = uint32_t((move_protocol::full_progress + 69) / 70);
    const auto fine_at = f.written_size();
    send(fine);
    const auto fine_done = wait(34, MoveStatus::Completed, Stage::Done);
    assert(fine_done.residual_x == 70 && !fine_done.residual_y);
    const auto fine_rows = f.since(fine_at);
    assert(fine_rows.size() == 70);
    for (size_t i = 0; i < fine_rows.size(); ++i) {
        const auto& row = fine_rows[i];
        assert(row.kind == REPORT_TRANSACTION_OUT && row.x == 1 && !row.y && !row.buttons);
        if (i)
            assert(row.at - fine_rows[i - 1].at >= microseconds(caps.poll_us));
    }

    // Sub-count steps round cumulatively. Only changed HID positions reach the writer.
    auto subcount = request(35, false);
    subcount.dx = 2;
    subcount.dy = 1;
    subcount.duration_us = 0;
    subcount.step_fraction = 0x20000000;
    const auto subcount_at = f.written_size();
    send(subcount);
    const auto subcount_done = wait(35, MoveStatus::Completed, Stage::Done);
    assert(subcount_done.residual_x == 2 && subcount_done.residual_y == 1);
    const auto subcount_rows = f.since(subcount_at);
    assert(subcount_rows.size() == 3);
    assert(subcount_rows[0].x == 1 && subcount_rows[0].y == 0);
    assert(subcount_rows[1].x == 0 && subcount_rows[1].y == 1);
    assert(subcount_rows[2].x == 1 && subcount_rows[2].y == 0);
}

void subscribed_physical_history() {
    Fixture f;
    std::this_thread::sleep_for(std::chrono::milliseconds(170));
    auto request = mouse_history::query(21, 2);
    std::array<uint8_t, 1024> packet{};
    f.send_bytes(request.data(), request.size());
    assert(recv(f.fd, packet.data(), packet.size(), 0) < 0);

    auto subscribe = mouse_history::query(21, 1);
    std::fill(subscribe.begin() + 4, subscribe.begin() + 8, 0);
    f.send_bytes(subscribe.data(), subscribe.size());
    f.physical(0, 4, -3);
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    f.send_bytes(request.data(), request.size());
    mouse_history::Reply history;
    assert(f.wait_until([&] {
        const auto n = recv(f.fd, packet.data(), packet.size(), 0);
        return n > 0 && mouse_history::parse_reply(packet.data(), size_t(n), history);
    }));
    assert(history.token == 2 && history.session == 21 &&
           history.generation == endpoint_snapshot().generation);
    assert((std::find(history.trace.begin(), history.trace.end(), std::array<int, 2>{4, -3}) !=
            history.trace.end()));

    const int other = test_client_socket();
    timeval timeout{0, 20000};
    setsockopt(other, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    assert(send(other, request.data(), request.size(), 0) == ssize_t(request.size()));
    assert(recv(other, packet.data(), packet.size(), 0) < 0);
    close(other);
}

void subscribed_guidance() {
    Fixture f;
    constexpr uint64_t session=41;
    f.physical(2);
    auto query=move_protocol::query(session,1,move_protocol::Feature::guidance);
    f.send_bytes(query.data(),query.size());
    std::array<uint8_t,256> bytes{};
    move_protocol::Capabilities caps;
    assert(f.wait_until([&] {
        const auto n=recv(f.fd,bytes.data(),bytes.size(),0);
        return n>0&&move_protocol::parse_capabilities(bytes.data(),size_t(n),caps);
    }));
    assert(caps.ready&&caps.session==session&&caps.feature==move_protocol::Feature::guidance&&!caps.flick());
    mouse_guidance::Plan plan{session,2,caps.epoch,caps.generation,1,0,2,{10,0,10'000,0,100,1,0}};
    const auto send_plan=[&] {
        plan.expires_ns=endpoint_snapshot().snapshot_ns+mouse_guidance::lifetime_ns;
        auto packet=mouse_guidance::packet(plan);
        f.send_bytes(packet.data(),packet.size());
    };
    const auto idle_reports=[&] {
        const auto rows=f.since(0);
        return std::count_if(rows.begin(),rows.end(),[](const Written& r){return !r.physical&&r.x==1&&r.buttons==2;});
    };
    send_plan();
    query[0]='U';query[1]='P';query[2]='S';query[3]='3';query[4]=query[5]=0;
    f.send_bytes(query.data(),query.size());
    assert(f.wait_until([&] {
        const auto n=recv(f.fd,bytes.data(),bytes.size(),0);
        return n>=4&&!std::memcmp(bytes.data(),"UPT3",4);
    }));
    assert(idle_reports()==0);
    ++plan.token;
    send_plan();
    assert(f.wait_until([&]{return idle_reports()==1;}));
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
    send_plan(); // A duplicate token cannot emit another idle step.
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
    assert(idle_reports()==1);
}

void restart_listener() {
    Fixture f;
    const auto epoch = [&] {
        const auto request = move_protocol::query(100, 200);
        f.send_bytes(request.data(), request.size());
        std::array<uint8_t, 1024> packet{};
        move_protocol::Capabilities reply;
        for (int attempt = 0; attempt < 30; ++attempt) {
            const int n = recv(f.fd, packet.data(), packet.size(), 0);
            if (n > 0 && move_protocol::parse_capabilities(packet.data(), size_t(n), reply)) {
                assert(reply.session == 100 && reply.token == 200 && reply.epoch && reply.ready);
                return reply.epoch;
            }
        }
        assert(false && "No capabilities reply from the UDP listener");
        return uint64_t{0};
    };
    const auto before = epoch();
    UdpServer conflict(19345);
    assert(!conflict.start());
    assert(epoch() == before);
    f.server.stop();

    setenv("USB_PROXY_BIND", "not-an-ip", 1);
    assert(!f.server.start());
    setenv("USB_PROXY_BIND", "127.0.0.1", 1);
    setenv("USB_PROXY_PEER", "not-an-ip", 1);
    assert(!f.server.start());
    setenv("USB_PROXY_PEER", "127.0.0.1", 1);
    assert(f.server.start());
    unsetenv("USB_PROXY_PEER");
    assert(epoch() != before);
    f.upx(0, 0, 1);
    f.wait_synthetic(1);
}

int main() {
    restart_listener();
    move_transaction_udp();
    timed_flick_udp();
    subscribed_physical_history();
    subscribed_guidance();
    no_endpoint_statuses();
    delayed_upx_replay_tests();
    Fixture f;
    // Physical right hold is never cleared by a zero-button UPX1 movement.
    f.physical(2);size_t start=f.written_size();f.upx(9,0,0);
    assert(f.wait_until([&]{return f.written_size()>start;}));auto rows=f.since(start);
    assert(rows.back().buttons==2&&rows.back().x==9);

    // Physical release leaves a persistent hold; persistent release leaves a physical hold.
    f.upx(0,0,1);f.wait_synthetic(1);auto released=f.physical(0);assert(uint8_t(released.data[0])==1);
    auto held=f.physical(2);assert(uint8_t(held.data[0])==3);f.upx(0,0,0);f.wait_synthetic(0);
    rows=f.since(0);assert(rows.back().buttons==2);f.physical(0);

    // Movement-only supersession cannot cross a genuine physical-report barrier.
    f.paused=true;auto superseded=endpoint_snapshot().superseded;
    f.upx(1);f.upx(2);f.barrier();
    assert(endpoint_snapshot().superseded==superseded+1&&endpoint_snapshot().synthetic_pending==1);
    f.queue_physical(0);f.upx(3);f.upx(4);f.barrier();
    assert(endpoint_snapshot().synthetic_pending==2);
    start=f.written_size();f.paused=false;f.cond.notify_all();
    assert(f.wait_until([&]{return f.written_size()>=start+2;}));rows=f.since(start);
    assert(rows[0].physical&&rows[0].x==2&&rows[1].x==4);f.wait_synthetic(0);

    const uint64_t session=0x1122334455667788ull;
    // Ownership is source IP/port based; a different UDP endpoint receives Busy.
    f.upx();f.barrier();
    int other=socket(AF_INET,SOCK_DGRAM,0);assert(other>=0);timeval other_timeout{1,0};
    setsockopt(other,SOL_SOCKET,SO_RCVTIMEO,&other_timeout,sizeof(other_timeout));
    sockaddr_in proxy{};proxy.sin_family=AF_INET;proxy.sin_port=htons(19345);inet_pton(AF_INET,"127.0.0.1",&proxy.sin_addr);
    assert(connect(other,reinterpret_cast<sockaddr*>(&proxy),sizeof(proxy))==0);
    auto other_request=click_protocol::request(click_protocol::Operation::Schedule,99,1,1,1,1000,0,
                                               click_protocol::VERSION2);
    assert(send(other,other_request.data(),other_request.size(),0)==ssize_t(other_request.size()));
    auto busy=recv_ack(other);assert(busy.status==Status::Busy&&busy.version==2);close(other);
    // Movement remains inside a scheduled press/release edge pair.
    start=f.written_size();f.schedule(session,10,1,1,50000,60000);
    assert(f.wait_ack(session,10,Status::Accepted).accepted==1);
    assert(f.wait_until([&]{auto v=f.since(start);return std::any_of(v.begin(),v.end(),[](auto& r){return r.kind==3;});}));
    f.upx(7);auto completed=f.wait_ack(session,10,Status::Completed,true);assert(completed.accepted==1&&completed.completed==1);
    rows=f.since(start);size_t press=rows.size(),move=rows.size(),release=rows.size();
    for(size_t i=0;i<rows.size();++i){if(rows[i].kind==3)press=std::min(press,i);if(rows[i].kind==1&&rows[i].x==7)move=std::min(move,i);if(rows[i].kind==4)release=std::min(release,i);}
    assert(press<move&&move<release&&rows[press].buttons==1&&rows[move].buttons==1&&rows[release].buttons==0);

    // Same-ID retry after a lost ACK remains exactly once; reordering is rejected.
    start=f.written_size();f.schedule(session,20,1,3,1000,20000);f.schedule(session,20,1,3,1000,20000);
    assert(f.wait_ack(session,20,Status::Accepted).accepted==3);assert(f.wait_ack(session,20,Status::Duplicate).accepted==3);
    f.schedule(session,20,1,4,1000,20000);assert(f.wait_ack(session,20,Status::Invalid).accepted==0);
    completed=f.wait_ack(session,20,Status::Completed,true);assert(completed.completed==3);
    rows=f.since(start);assert(std::count_if(rows.begin(),rows.end(),[](auto& r){return r.command==20&&r.kind==3;})==3);
    assert(std::count_if(rows.begin(),rows.end(),[](auto& r){return r.command==20&&r.kind==4;})==3);
    start=f.written_size();f.schedule(session,20,1,3,1000,20000);
    assert(f.wait_ack(session,20,Status::Completed).completed==3);
    assert(f.written_size()==start);
    f.schedule(session,19,1,1,1000,20000);assert(f.wait_ack(session,19,Status::StaleCommand).accepted==0);

    // Defined conflicts and validation errors never create synthetic state.
    f.physical(1);f.schedule(session,21,1,1,1000,20000);assert(f.wait_ack(session,21,Status::ButtonActive).accepted==0);f.physical(0);
    f.upx(0,0,1);f.wait_synthetic(1);f.schedule(session,21,1,1,1000,20000);
    assert(f.wait_ack(session,21,Status::ButtonActive).accepted==0);f.upx();f.wait_synthetic(0);
    f.schedule(session,21,8,1,1000,20000);assert(f.wait_ack(session,21,Status::UnsupportedButton).accepted==0);
    f.schedule(session,21,1,1,1,2);assert(f.wait_ack(session,21,Status::Invalid).accepted==0);f.wait_synthetic(0);
    f.hold_release=true;f.release_gate=false;f.release_held=false;
    f.schedule(session,22,1,3,1000,0,click_protocol::VERSION2);
    auto accepted_v2=f.wait_ack(session,22,Status::Accepted);assert(accepted_v2.version==2&&accepted_v2.accepted==3);
    assert(f.wait_until([&]{return f.release_held.load();}));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    assert(endpoint_snapshot().synthetic_pending==1); // release completion gates the next v2 press
    f.release_gate=true;
    auto completed_v2=f.wait_ack(session,22,Status::Completed,true);assert(completed_v2.version==2&&completed_v2.completed==3);

    // A physical hold beginning during a click makes the release non-visible and ends ButtonActive.
    f.schedule(session,23,1,1,50000,0,click_protocol::VERSION2);
    assert(f.wait_ack(session,23,Status::Accepted).accepted==1);
    assert(f.wait_until([&]{auto v=f.since(0);return std::any_of(v.begin(),v.end(),[](auto& row){return row.command==23&&row.kind==3;});}));
    f.physical(1);auto became_active=f.wait_ack(session,23,Status::ButtonActive,true);
    assert(became_active.accepted==1&&became_active.completed==0);f.physical(0);f.wait_synthetic(0);

    // A conflict after partial progress retains the original accepted count and truthful progress.
    start=f.written_size();f.schedule(session,24,1,3,1000,50000,click_protocol::VERSION2);
    assert(f.wait_ack(session,24,Status::Accepted).accepted==3);
    assert(f.wait_until([&]{auto v=f.since(start);return std::any_of(v.begin(),v.end(),[](auto& row){
        return row.command==24&&row.kind==REPORT_CLICK_RELEASE&&row.index==0;
    });}));
    f.physical(1);auto partial=f.wait_ack(session,24,Status::ButtonActive,true);
    assert(partial.accepted==3&&partial.completed==1);f.physical(0);f.wait_synthetic(0);

    // Bounded scheduler queue reports overload, release-all cancels it, then capacity recovers.
    f.paused=true;
    for(uint64_t id=100;id<164;++id){f.schedule(session,id,1,1,1000,20000);assert(f.wait_ack(session,id,Status::Accepted).accepted==1);}
    f.schedule(session,164,1,1,1000,20000);assert(f.wait_ack(session,164,Status::QueueFull).accepted==0);
    f.paused=false;f.cond.notify_all();assert(f.wait_ack(session,100,Status::Completed,true).completed==1);
    f.schedule(session,164,1,1,1000,20000);assert(f.wait_ack(session,164,Status::Accepted).accepted==1);
    f.paused=true;
    f.release_all(session,200);assert(f.wait_ack(session,200,Status::Accepted).accepted==0);
    // A physical report can remain in the same bounded FIFO and is not purged with synthetic traffic.
    f.queue_physical(0);
    f.paused=false;f.cond.notify_all();assert(f.wait_ack(session,200,Status::Completed,true).completed==0);f.wait_synthetic(0);
    f.schedule(session,199,1,1,1000,20000);assert(f.wait_ack(session,199,Status::StaleCommand).accepted==0);
    f.schedule(session,201,1,1,1000,20000);assert(f.wait_ack(session,201,Status::Accepted).accepted==1);
    assert(f.wait_ack(session,201,Status::Completed,true).completed==1);

    // A USB writer failure cancels accepted work and cannot leave an applied press stuck.
    f.fail_next_synthetic=true;f.schedule(session,250,1,2,1000,20000);
    assert(f.wait_ack(session,250,Status::Accepted).accepted==2);
    auto failed=f.wait_ack(session,250,Status::Cancelled,true);assert(failed.completed==0);
    f.wait_synthetic(0);

    // Timeout during a sequence cancels remaining clicks and emits a release.
    f.schedule(session,300,1,100,1000,20000);assert(f.wait_ack(session,300,Status::Accepted).accepted==100);
    auto cancelled=f.wait_ack(session,300,Status::Cancelled,false,std::chrono::seconds(2));
    assert(cancelled.completed<cancelled.accepted);f.wait_synthetic(0);

    // Layout generation changes cancel accepted work and invalidate queued synthetic edges.
    f.schedule(session,400,1,10,50000,60000);assert(f.wait_ack(session,400,Status::Accepted).accepted==10);
    assert(f.wait_until([&]{auto v=f.since(0);return std::any_of(v.begin(),v.end(),[](auto& r){return r.command==400&&r.kind==3;});}));
    set_mouse_protocol(0,true);
    cancelled=f.wait_ack(session,400,Status::Cancelled,false,std::chrono::seconds(2));assert(cancelled.completed<10);
    start=f.written_size();f.physical(0);
    assert(f.wait_until([&]{auto v=f.since(start);return std::any_of(v.begin(),v.end(),[](auto& r){return r.kind==REPORT_RELEASE_ALL;});}));
    f.wait_synthetic(0);

    // Sustained simulated writer tests at 10, 25, and 50 CPS. These are not hardware rate claims.
    auto rate=[&](uint64_t id,uint32_t cps) {
        constexpr uint32_t count=12;size_t at=f.written_size();uint32_t interval=1000000/cps;
        f.schedule(session,id,1,count,1000,interval);assert(f.wait_ack(session,id,Status::Accepted).accepted==count);
        auto done=f.wait_ack(session,id,Status::Completed,true,std::chrono::seconds(4));
        assert(done.accepted==count&&done.completed==count);auto v=f.since(at);
        assert(std::count_if(v.begin(),v.end(),[&](auto& r){return r.command==id&&r.kind==3;})==count);
        assert(std::count_if(v.begin(),v.end(),[&](auto& r){return r.command==id&&r.kind==4;})==count);
        f.wait_synthetic(0);
    };
    rate(500,10);rate(501,25);rate(502,50);

    // Receiver restarts do not exhaust the 32 active-session table.
    for(uint64_t client=0;client<40;++client) {
        uint64_t restarted=0x9000+client;f.schedule(restarted,10,1,1,1000,0,click_protocol::VERSION2);
        assert(f.wait_ack(restarted,10,Status::Accepted).accepted==1);
        assert(f.wait_ack(restarted,10,Status::Completed,true).completed==1);
    }
    f.schedule(0x9000,9,1,1,1000,0,click_protocol::VERSION2);
    assert(f.wait_ack(0x9000,9,Status::StaleCommand).accepted==0);
    f.schedule(0x9000,10,1,1,1000,0,click_protocol::VERSION2);
    assert(f.wait_ack(0x9000,10,Status::Completed).completed==1);

    // A terminal retry can move to a new source port after the old lease expires.
    int moved=socket(AF_INET,SOCK_DGRAM,0);assert(moved>=0);timeval moved_timeout{1,0};
    setsockopt(moved,SOL_SOCKET,SO_RCVTIMEO,&moved_timeout,sizeof(moved_timeout));
    sockaddr_in moved_proxy{};moved_proxy.sin_family=AF_INET;moved_proxy.sin_port=htons(19345);
    inet_pton(AF_INET,"127.0.0.1",&moved_proxy.sin_addr);
    assert(connect(moved,reinterpret_cast<sockaddr*>(&moved_proxy),sizeof(moved_proxy))==0);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    auto moved_retry=click_protocol::request(click_protocol::Operation::Schedule,0x9000,10,1,1,1000,0,
                                             click_protocol::VERSION2);
    assert(send(moved,moved_retry.data(),moved_retry.size(),0)==ssize_t(moved_retry.size()));
    assert(wait_fd_ack(moved,0x9000,10,Status::Completed).completed==1);close(moved);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));f.upx();f.barrier();

    // ReleaseAll remains admissible when all active session slots own pending work.
    f.paused=true;
    for(uint64_t client=0;client<32;++client) {
        uint64_t protected_session=0xa000+client;
        f.schedule(protected_session,20,1,1,1000,0,click_protocol::VERSION2);
        assert(f.wait_ack(protected_session,20,Status::Accepted).accepted==1);
    }
    f.release_all(0xb000,20);assert(f.wait_ack(0xb000,20,Status::Accepted).accepted==0);
    f.paused=false;f.cond.notify_all();
    assert(f.wait_ack(0xb000,20,Status::Completed,true).completed==0);f.wait_synthetic(0);
    f.schedule(0xa000,19,1,1,1000,0,click_protocol::VERSION2);
    assert(f.wait_ack(0xa000,19,Status::StaleCommand).accepted==0);

    // Shutdown clears a persistent hold and leaves no synthetic button stuck.
    f.upx(0,0,1);f.wait_synthetic(1);f.server.stop();
    assert(f.wait_until([&]{std::lock_guard<std::mutex> lock(f.written_mutex);return !f.written.empty()&&f.written.back().buttons==0;}));
    std::cout<<"UDP state, UPX1 replay, ordering, idempotency, overload, watchdog, generation, and 10/25/50 CPS simulation passed\n";
}
