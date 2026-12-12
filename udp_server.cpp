#include "udp_server.h"
#include "click_protocol.h"
#include "move_executor.h"
#include "session_tracker.h"
#include "scheduler_wait.h"
#include "telemetry_protocol.h"
#include "upx_replay.h"
#include <arpa/inet.h>
#include <poll.h>
#include <unistd.h>
#include <sstream>
#include <cstdlib>
#include <array>
#include <list>
#include <deque>
#include <algorithm>
#include <limits>
#include <random>

namespace {
using Clock=std::chrono::steady_clock;
constexpr size_t MAX_CLICK_COMMANDS=64;
constexpr size_t MAX_CACHE_RECORDS=256;
uint64_t now_ns(){return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();}
uint32_t saturate(uint64_t value){return uint32_t(std::min<uint64_t>(value,std::numeric_limits<uint32_t>::max()));}

struct Key {uint64_t session=0,command=0;bool operator==(const Key& b)const{return session==b.session&&command==b.command;}};
struct CachedCommand {
    Key key;click_protocol::Request request;uint8_t button=0;uint32_t accepted=0,completed=0;
    click_protocol::Status status=click_protocol::Status::Accepted;bool terminal=false;
    sockaddr_in peer{};
    bool movement=false;move_protocol::Request move_request;move_protocol::Ack move_ack;
};
enum class ClickPhase {AwaitPress,PressInflight,Holding,AwaitRelease,ReleaseInflight};
struct ClickWork {
    Key key;uint8_t button=0;uint32_t count=0,press_us=0,interval_us=0,index=0;
    uint64_t press_written_ns=0,due_ns=0;ClickPhase phase=ClickPhase::AwaitPress;
    uint8_t version=click_protocol::VERSION1;bool blocked=false,binary=false;
};
bool same_request(const click_protocol::Request& a,const click_protocol::Request& b) {
    return a.version==b.version&&a.operation==b.operation&&a.button==b.button&&a.count==b.count&&
        a.press_us==b.press_us&&a.interval_us==b.interval_us;
}
uint64_t random_epoch() {
    std::random_device source;uint64_t value=(uint64_t(source())<<32)^source()^now_ns()^
        (uint64_t(getpid())<<17);
    return value?value:1;
}
}

static bool parse_udp_addresses(sockaddr_in& address, std::optional<uint32_t>& allowed_ip) {
    if(const char* peer=std::getenv("USB_PROXY_PEER")) {
        in_addr allowed{};
        if(inet_pton(AF_INET,peer,&allowed)!=1){fprintf(stderr,"Invalid USB_PROXY_PEER\n");return false;}
        allowed_ip=allowed.s_addr;
    }
    const char* bind_ip=std::getenv("USB_PROXY_BIND");
    if(inet_pton(AF_INET,bind_ip?bind_ip:"0.0.0.0",&address.sin_addr)!=1) {
        fprintf(stderr,"Invalid USB_PROXY_BIND\n");
        return false;
    }
    return true;
}

bool UdpServer::check_config() {
    sockaddr_in address{};
    std::optional<uint32_t> allowed_ip;
    if (!parse_udp_addresses(address, allowed_ip)) return false;
    const char* interface_ip = std::getenv("USB_PROXY_BIND");
    const char* peer = std::getenv("USB_PROXY_PEER");
    printf("Listen address  %s\n", interface_ip ? interface_ip : "all IPv4 interfaces");
    printf("Allowed peer    %s\n", peer ? peer : "any (set USB_PROXY_PEER to restrict)");
    return true;
}

bool UdpServer::start() {
    if(running)return true;
    stop();
    std::optional<uint32_t> allowed_ip;
    sockaddr_in address{};
    address.sin_family=AF_INET;
    address.sin_port=htons(port);
    if (!parse_udp_addresses(address, allowed_ip)) return false;
    sockfd=socket(AF_INET,SOCK_DGRAM|SOCK_CLOEXEC,0);if(sockfd<0){perror("socket");return false;}
    int size=65536;setsockopt(sockfd,SOL_SOCKET,SO_RCVBUF,&size,sizeof(size));
    if(bind(sockfd,reinterpret_cast<sockaddr*>(&address),sizeof(address))<0) {
        perror("UDP bind");close(sockfd);sockfd=-1;return false;
    }
    auto wake=std::make_shared<SchedulerEvent>();
    auto timer=std::make_unique<SchedulerTimer>();
    if(wake->fd()<0||timer->fd()<0) {
        perror("UDP scheduler fd");close(sockfd);sockfd=-1;return false;
    }
    wake_=std::move(wake);
    running=true;
    try {
        server_thread=std::thread([this,timer=std::move(timer),allowed_ip]{server_loop(*timer,allowed_ip);});
    } catch(...) {
        stop();
        throw;
    }
    return true;
}
void UdpServer::stop(){
    running=false;
    if(wake_)wake_->signal();
    join();
    wake_.reset();
    if(sockfd>=0){close(sockfd);sockfd=-1;}
}
void UdpServer::join(){if(server_thread.joinable())server_thread.join();}

void UdpServer::server_loop(SchedulerTimer& timer, std::optional<uint32_t> allowed_ip) {
    auto wake=wake_;
    auto mixer_subscription=subscribe_mouse_scheduler([wake]{wake->signal();});
    uint64_t click_retry=0;
    const uint64_t server_epoch=random_epoch();
    uint8_t persistent_buttons=0,scheduled_buttons=0;uint64_t tracked_generation=0;
    sockaddr_in owner{};bool owned=false;
    auto last=Clock::now();std::list<CachedCommand> cache;std::deque<ClickWork> work;
    MoveExecutor mover;
    click_sessions::Tracker sessions;uint64_t accepted_total=0,completed_total=0;
    // This history is independent of the controller lease and synthetic resets.
    upx_replay::Tracker movement_replay;
    bool release_pending=false,release_inflight=false;Key release_key{};
    proxy_telemetry::Subscription subscription;proxy_telemetry::Snapshot previous_telemetry;
    sockaddr_in subscriber{};uint64_t last_telemetry=0,last_steering_token=0,last_guidance_token=0;

    auto same_peer=[](const sockaddr_in& a,const sockaddr_in& b){return a.sin_addr.s_addr==b.sin_addr.s_addr&&a.sin_port==b.sin_port;};
    auto depth=[&](){return uint16_t(std::min<size_t>(65535,work.size()+(release_pending?1:0)));};
    auto find_cache=[&](const Key& key)->CachedCommand* {for(auto& c:cache)if(c.key==key)return &c;return nullptr;};
    auto send_packet=[&](const sockaddr_in& to,const void* bytes,size_t size){
        sendto(sockfd,bytes,size,MSG_DONTWAIT,reinterpret_cast<const sockaddr*>(&to),sizeof(to));
    };
    auto send_ack=[&](const sockaddr_in& to,const Key& key,uint8_t button,click_protocol::Status status,
                      uint32_t accepted,uint32_t completed,uint8_t version) {
        click_protocol::Ack ack{status,button,key.session,key.command,server_epoch,accepted,completed,depth()};
        ack.version=version;
        auto packet=click_protocol::packet(ack);send_packet(to,packet.data(),packet.size());
    };
    auto send_cached=[&](CachedCommand& command,click_protocol::Status override_status) {
        if(command.movement){auto packet=move_protocol::packet(command.move_ack);send_packet(command.peer,packet.data(),packet.size());return;}
        send_ack(command.peer,command.key,command.button,override_status,command.accepted,command.completed,
                 command.request.version);
    };
    auto terminal=[&](const Key& key,click_protocol::Status status) {
        if(auto* c=find_cache(key)){c->status=status;c->terminal=true;send_cached(*c,status);}
    };
    auto sync_move=[&]() {
        const auto& a=mover.ack();if(!a.session)return;
        if(auto* c=find_cache({a.session,a.command})){
            bool changed=move_protocol::packet(c->move_ack)!=move_protocol::packet(a);
            c->move_ack=a;c->terminal=move_protocol::terminal(a.status);
            if(changed)send_cached(*c,c->status);
        }
    };
    auto cancel_work=[&]() {
        while(!work.empty()) {
            auto click=work.front();work.pop_front();
            if(click.binary)terminal(click.key,click_protocol::Status::Cancelled);
        }
        scheduled_buttons=0;
    };
    auto begin_reset=[&](bool attach_release,const Key& key) {
        mover.stop(move_protocol::Status::Cancelled,now_ns());sync_move();
        if(attach_release&&release_key.session&&!(release_key==key))
            terminal(release_key,click_protocol::Status::Cancelled);
        cancel_work();persistent_buttons=scheduled_buttons=0;click_retry=0;
        auto cleared=clear_synthetic_state();tracked_generation=cleared.generation;
        // Release is an obligation, not a one-shot enqueue. Temporary endpoint
        // loss, layout changes, watchdog cleanup and writer failures leave it
        // pending until a full writer completion is observed.
        release_inflight=false;release_pending=true;
        if(attach_release)release_key=key;
    };
    auto remove_old_cache=[&]() {
        while(cache.size()>=MAX_CACHE_RECORDS) {
            auto it=std::find_if(cache.begin(),cache.end(),[](const CachedCommand& c){return c.terminal;});
            if(it==cache.end())break;cache.erase(it);
        }
    };
    auto accept_record=[&](const click_protocol::Request& request,const sockaddr_in& from,uint32_t accepted)->CachedCommand* {
        remove_old_cache();if(cache.size()>=MAX_CACHE_RECORDS)return nullptr;
        CachedCommand c;c.key={request.session,request.command};c.request=request;c.button=request.button;
        c.accepted=accepted;c.peer=from;
        cache.push_back(c);return &cache.back();
    };
    auto session_protected=[&](uint64_t session) {
        return std::any_of(cache.begin(),cache.end(),[&](const CachedCommand& command){
            return command.key.session==session&&!command.terminal;
        });
    };
    auto finish_front=[&](click_protocol::Status status) {
        if(work.empty())return;auto click=work.front();work.pop_front();scheduled_buttons=0;
        if(click.binary)terminal(click.key,status);
    };
    auto click_deadline=[&](const EndpointSnapshot& endpoint,uint64_t now) -> uint64_t {
        if(release_pending)
            return endpoint.ready&&!release_inflight?std::max(now,click_retry):UINT64_MAX;
        if(work.empty())return UINT64_MAX;
        const auto& click=work.front();
        if(click.phase==ClickPhase::PressInflight||click.phase==ClickPhase::ReleaseInflight)return UINT64_MAX;
        return std::max(click.due_ns,click_retry);
    };
    auto scheduler_tick=[&](const EndpointSnapshot& endpoint,uint64_t now) {
        if(now<click_deadline(endpoint,now))return;
        click_retry=0;
        auto retry=[&](EnqueueResult result) {
            if(result==EnqueueResult::Unsupported)begin_reset(false,{});
            else if(result!=EnqueueResult::Ok)click_retry=now+uint64_t(endpoint.poll_us)*1000;
        };
        if(release_pending) {
            auto result=enqueue_report(MouseCommand{},0,0,REPORT_RELEASE_ALL,false,release_key.session,
                                       release_key.command,0,0,UINT64_MAX,endpoint.generation);
            if(result==EnqueueResult::Ok)release_inflight=true;
            else click_retry=now+uint64_t(endpoint.poll_us)*1000;
            return;
        }
        auto& click=work.front();uint8_t bit=uint8_t(1u<<(click.button-1));
        if(click.phase==ClickPhase::AwaitPress) {
            if(!endpoint.ready||endpoint.generation!=tracked_generation){begin_reset(false,{});return;}
            if((endpoint.physical|persistent_buttons|scheduled_buttons)&bit){finish_front(click_protocol::Status::ButtonActive);return;}
            uint8_t next=scheduled_buttons|bit;
            auto result=enqueue_report(MouseCommand{},persistent_buttons,next,REPORT_CLICK_PRESS,false,
                                       click.key.session,click.key.command,click.index,click.button,UINT64_MAX,endpoint.generation);
            if(result==EnqueueResult::Ok){scheduled_buttons=next;click.phase=ClickPhase::PressInflight;}
            else retry(result);
        } else {
            uint8_t next=scheduled_buttons&~bit;
            auto result=enqueue_report(MouseCommand{},persistent_buttons,next,REPORT_CLICK_RELEASE,false,
                                       click.key.session,click.key.command,click.index,click.button,UINT64_MAX,endpoint.generation);
            if(result==EnqueueResult::Ok){scheduled_buttons=next;click.phase=ClickPhase::ReleaseInflight;}
            else retry(result);
        }
    };

    auto process_writer_events=[&]() {
        for(const auto& event:take_writer_events()) {
            mover.event(event);sync_move();
            if(!event.success) {
                begin_reset(false,{});owned=false;
                continue;
            }
            if(event.kind==REPORT_RELEASE_ALL&&event.finished&&release_inflight&&event.session==release_key.session&&event.command==release_key.command) {
                release_inflight=false;
                release_pending=false;if(release_key.session)terminal(release_key,click_protocol::Status::Completed);release_key={};
                continue;
            }
            if(work.empty())continue;auto& click=work.front();
            if(event.session!=click.key.session||event.command!=click.key.command||event.index!=click.index)continue;
            uint8_t bit=uint8_t(1u<<(click.button-1));
            if(event.kind==REPORT_CLICK_PRESS&&click.phase==ClickPhase::PressInflight) {
                click.press_written_ns=event.written_ns;click.blocked=event.blocked;
                uint64_t delay=click.blocked?0:uint64_t(click.press_us)*1000;
                click.due_ns=event.written_ns>std::numeric_limits<uint64_t>::max()-delay?
                    std::numeric_limits<uint64_t>::max():event.written_ns+delay;
                click.phase=click.blocked?ClickPhase::AwaitRelease:ClickPhase::Holding;
            } else if(event.kind==REPORT_CLICK_RELEASE&&click.phase==ClickPhase::ReleaseInflight) {
                if(click.blocked||(event.final_buttons&bit)){finish_front(click_protocol::Status::ButtonActive);continue;}
                ++click.index;++completed_total;if(auto* c=find_cache(click.key))c->completed=click.index;
                if(click.index>=click.count){finish_front(click_protocol::Status::Completed);continue;}
                click.phase=ClickPhase::AwaitPress;click.blocked=false;
                uint64_t base=click.version==click_protocol::VERSION2?event.written_ns:click.press_written_ns;
                uint64_t delay=uint64_t(click.interval_us)*1000;
                click.due_ns=base>std::numeric_limits<uint64_t>::max()-delay?
                    std::numeric_limits<uint64_t>::max():base+delay;
            }
        }
    };

    bool udp_ready=false;
    while(running) {
        auto snapshot=endpoint_snapshot();
        if(!tracked_generation&&snapshot.ready)tracked_generation=snapshot.generation;
        if(tracked_generation&&snapshot.generation!=tracked_generation) {
            begin_reset(false,{});owned=false;
            snapshot=endpoint_snapshot();tracked_generation=snapshot.generation;
        }
        process_writer_events();
        if(take_writer_overflow()) {
            begin_reset(false,{});owned=false;
        }
        const auto watchdog_deadline=owned
            ? uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(last.time_since_epoch()).count())+250000000
            : UINT64_MAX;
        if(now_ns()>=watchdog_deadline) {
            begin_reset(false,{});owned=false;
        }
        for(unsigned transition=0;transition<8&&running;++transition) {
            const auto now=now_ns();
            snapshot=endpoint_snapshot();
            if(mover.tick(snapshot,now)){sync_move();begin_reset(false,{});}
            sync_move();
            scheduler_tick(snapshot,now);
            if(std::min(mover.next_deadline(now),click_deadline(snapshot,now))>now)break;
        }

        auto telemetry_now=now_ns();
        if(subscription.alive(telemetry_now)) {
            auto e=endpoint_snapshot();proxy_telemetry::Snapshot t;
            t.ready=e.ready;t.physical=e.physical;t.persistent=e.persistent;t.scheduled=e.scheduled;
            t.xmin=e.xmin;t.xmax=e.xmax;t.ymin=e.ymin;t.ymax=e.ymax;
            t.physical_dx=e.physical_dx;t.physical_dy=e.physical_dy;t.accepted=saturate(accepted_total);
            t.completed=saturate(completed_total);t.active=work.empty()?0:1;
            t.queued=uint16_t(work.size()>1?std::min<size_t>(65535,work.size()-1):0);t.generation=e.generation;
            t.poll_us=e.poll_us;t.physical_age_us=e.physical_age_us;t.physical_received=e.physical_received;
            t.physical_submitted=e.physical_submitted;t.output_queue=e.output_queue;
            t.synthetic_pending=e.synthetic_pending;t.superseded=e.superseded;t.writer_failures=e.writer_failures;
            t.snapshot_ns=e.snapshot_ns;t.cumulative_x=e.cumulative_x;t.cumulative_y=e.cumulative_y;
            if(!(t==previous_telemetry)||telemetry_now-last_telemetry>=10000000) {
                if(subscription.version==1){auto packet=subscription.packet1(server_epoch,t);send_packet(subscriber,packet.data(),packet.size());}
                else if(subscription.version==2){auto packet=subscription.packet2(server_epoch,t);send_packet(subscriber,packet.data(),packet.size());}
                else {auto packet=subscription.packet3(server_epoch,t);send_packet(subscriber,packet.data(),packet.size());}
                previous_telemetry=t;last_telemetry=telemetry_now;
            }
        }

        const auto deadline_now=now_ns();
        auto deadline=std::min(mover.next_deadline(deadline_now),click_deadline(snapshot,deadline_now));
        if(owned)deadline=std::min(deadline,watchdog_deadline);
        if(subscription.alive(deadline_now))
            deadline=std::min(deadline,std::min(last_telemetry+10000000,subscription.last_ns+100000001));
        if(!timer.arm(deadline)){perror("UDP scheduler timer");break;}
        if(!running)break;
        pollfd pollers[]={{sockfd,POLLIN,0},{wake->fd(),POLLIN,0},{timer.fd(),POLLIN,0}};
        if(poll(pollers,3,udp_ready?0:-1)<0) {
            if(errno==EINTR)continue;
            perror("UDP scheduler poll");break;
        }
        if(!running)break;
        const bool woke=(pollers[1].revents&POLLIN)!=0;
        const bool timer_due=(pollers[2].revents&POLLIN)!=0;
        if(woke) {
            consume_scheduler_fd(wake->fd());
            mover.writer_progress();click_retry=0;
        }
        if(timer_due)timer.consume();
        const bool process_udp=udp_ready||(!(woke||timer_due)&&(pollers[0].revents&POLLIN));
        udp_ready=(pollers[0].revents&POLLIN)!=0&&!process_udp;
        if(!process_udp) {
            if(woke||timer_due)continue;
            break;
        }
        uint8_t data[1024];sockaddr_in from{};socklen_t length=sizeof(from);
        int n=recvfrom(sockfd,data,sizeof(data),MSG_TRUNC|MSG_DONTWAIT,reinterpret_cast<sockaddr*>(&from),&length);
        if(n<=0||n>int(sizeof(data)))continue;
        if(allowed_ip&&from.sin_addr.s_addr!=*allowed_ip)continue;
        auto reply=[&](const std::string& reply_text){send_packet(from,reply_text.data(),reply_text.size());};

        uint64_t history_session=0,history_token=0;
        if(mouse_history::parse_query(data,size_t(n),history_session,history_token)) {
            // Only the active telemetry peer can request recent physical movement.
            if(subscription.version==3&&subscription.alive(now_ns())&&
               subscription.client==history_session&&same_peer(subscriber,from)) {
                mouse_history::Reply history;
                history.session=history_session;history.token=history_token;history.epoch=server_epoch;
                if(physical_mouse_history(history)) {
                    const auto packet=mouse_history::packet(history);
                    send_packet(from,packet.data(),packet.size());
                }
            }
            continue;
        }
        if(n>=4&&!std::memcmp(data,"UPJ1",4)) {
            mouse_history::Steering plan;
            const auto now=now_ns();
            if(mouse_history::parse_steering(data,size_t(n),plan)&&plan.epoch==server_epoch&&
               same_peer(subscriber,from)&&subscription.alive(now)&&subscription.version==3&&
               plan.session==subscription.client&&plan.token>last_steering_token) {
                last_steering_token=plan.token;
                if(!plan.angle_cdeg) {
                    set_mouse_steering(plan);
                } else if((!owned||same_peer(owner,from))&&!mover.active()&&work.empty()&&!release_pending&&
                          set_mouse_steering(plan)) {
                    owner=from;owned=true;last=Clock::now();tracked_generation=plan.generation;
                }
            }
            continue;
        }
        if(n>=4&&!std::memcmp(data,"UPG1",4)) {
            mouse_guidance::Plan plan;
            if(mouse_guidance::parse(data,size_t(n),plan)&&plan.epoch==server_epoch&&
               same_peer(subscriber,from)&&subscription.alive(now_ns())&&subscription.version==3&&
               plan.session==subscription.client&&plan.token>last_guidance_token) {
                last_guidance_token=plan.token;
                if(!plan.engagement) {
                    set_mouse_guidance(plan);
                } else if((!owned||same_peer(owner,from))&&!mover.active()&&work.empty()&&!release_pending&&
                          set_mouse_guidance(plan)) {
                    owner=from;owned=true;last=Clock::now();tracked_generation=plan.generation;
                }
            }
            continue;
        }
        if(n>=4&&(!std::memcmp(data,"UPS1",4)||!std::memcmp(data,"UPS2",4)||!std::memcmp(data,"UPS3",4))) {
            if(subscription.alive(now_ns())&&!same_peer(subscriber,from)){reply("busy");continue;}
            const auto previous_client=subscription.client;
            const auto previous_version=subscription.version;
            if(subscription.accept(data,size_t(n),now_ns())) {
                if(subscription.client!=previous_client||subscription.version!=previous_version||
                   !same_peer(subscriber,from)) {
                    last_steering_token=last_guidance_token=0;
                    clear_mouse_steering();
                    clear_mouse_guidance();
                }
                subscriber=from;last_telemetry=0;
            }
            continue;
        }
        if(n>=4&&!std::memcmp(data,"UPQ1",4)) {
            uint64_t session=0,token=0;
            move_protocol::Feature feature;
            if(move_protocol::parse_query(data,size_t(n),session,token,feature)) {
                auto e=endpoint_snapshot();move_protocol::Capabilities c;
                c.ready=e.ready;c.feature=feature;c.buttons=e.supported;c.session=session;c.token=token;c.epoch=server_epoch;
                c.generation=e.generation;c.layout=e.layout;c.poll_us=e.poll_us;
                c.xmin=e.xmin;c.xmax=e.xmax;c.ymin=e.ymin;c.ymax=e.ymax;
                auto packet=move_protocol::packet(c);send_packet(from,packet.data(),packet.size());
            }
            continue;
        }
        if(n>=4&&!std::memcmp(data,"UPM1",4)) {
            using MS=move_protocol::Status;using MO=move_protocol::Operation;
            move_protocol::Request r;
            if(!move_protocol::parse(data,size_t(n),r))continue;
            Key key{r.session,r.command};
            auto reject=[&](MS status){move_protocol::Ack a;a.session=r.session;a.command=r.command;
                a.epoch=server_epoch;a.generation=endpoint_snapshot().generation;a.status=status;
                auto packet=move_protocol::packet(a);send_packet(from,packet.data(),packet.size());};
            if(owned&&!same_peer(owner,from)){reject(MS::Busy);continue;}
            if(r.epoch!=server_epoch){reject(MS::EndpointChanged);continue;}
            if(auto* prior=find_cache(key)) {
                if(!prior->movement||!move_protocol::same(prior->move_request,r)){reject(MS::Invalid);continue;}
                prior->peer=from;
                if(!prior->terminal){
                    if(r.operation==MO::Continue)mover.proceed();
                    if(r.operation==MO::Cancel)mover.cancel();
                }
                owner=from;owned=true;last=Clock::now();send_cached(*prior,prior->status);continue;
            }
            const auto admitted_at=now_ns();
            const bool fence=r.flick()&&r.operation==MO::Cancel;
            if((r.operation!=MO::Execute&&!fence)||sessions.stale(r.session,r.command,admitted_at)){
                reject(MS::Stale);continue;
            }
            auto e=endpoint_snapshot();
            if(!e.ready){reject(MS::NotReady);continue;}
            if(e.generation!=r.generation){reject(MS::EndpointChanged);continue;}
            if(fence){
                // Cancel may overtake the first Execute. Reserve its ID without touching the writer.
                remove_old_cache();
                if(cache.size()>=MAX_CACHE_RECORDS||!sessions.admit(r.session,admitted_at,false,session_protected)){
                    reject(MS::QueueFull);continue;
                }
                CachedCommand c;c.key=key;c.peer=from;c.movement=true;c.terminal=true;c.move_request=r;
                c.move_ack={MS::Cancelled,move_protocol::Stage::Done,0,r.session,r.command,r.epoch,r.generation,admitted_at};
                cache.push_back(c);
                sessions.accept(r.session,r.command,admitted_at);
                send_cached(cache.back(),cache.back().status);continue;
            }
            if(r.flick()&&(r.expires_ns<admitted_at||r.expires_ns-admitted_at>250000000)){
                reject(MS::Stale);continue;
            }
            if(mover.active()||!work.empty()||release_pending||e.synthetic_pending||e.output_queue){reject(MS::Busy);continue;}
            if((r.button?(e.physical&(1u<<(r.button-1))):e.physical)||persistent_buttons||scheduled_buttons||e.persistent||e.scheduled){reject(MS::ButtonActive);continue;}
            if(r.button&&(!(e.supported&(1u<<(r.button-1)))||r.press_us<e.poll_us)){reject(MS::Invalid);continue;}
            auto segments=[](int n,int minimum,int maximum)->uint64_t {
                if(!n)return 0;
                int64_t span=n>0?maximum:-int64_t(minimum);
                return span>0?(uint64_t(n>0?n:-int64_t(n))+uint64_t(span)-1)/uint64_t(span):1000000;
            };
            auto reports=[&](int x,int y){return std::max(segments(x,e.xmin,e.xmax),segments(y,e.ymin,e.ymax));};
            const auto out=reports(r.dx,r.dy);
            const auto back=r.stays_at_target()?0:reports(-r.dx,-r.dy);
            int steps=1;
            uint64_t outward_reports=out, pacing_us=r.duration_us;
            if(r.step_fraction){
                steps=int(r.pixel_steps());
                outward_reports=0;
                int previous_x=0,previous_y=0;
                for(int step=1;step<=steps;++step){
                    const int x=r.step_position(r.dx,step),y=r.step_position(r.dy,step);
                    outward_reports+=reports(x-previous_x,y-previous_y);
                    previous_x=x;previous_y=y;
                }
                pacing_us=out?((steps-1)*r.step_interval_ns(e.poll_us)+999)/1000:0;
            }else if(r.duration_us&&out&&e.poll_us){
                const auto counts=std::max(std::abs(r.dx),std::abs(r.dy));
                const auto timed_steps=std::min({32u,uint32_t(counts),1+r.duration_us/e.poll_us});
                steps=int(std::max(out,uint64_t(timed_steps)));
                outward_reports=steps;
            }
            uint64_t minimum=(outward_reports+back)*e.poll_us+pacing_us;
            if(!r.stays_at_target())minimum+=uint64_t(r.settle_us)+r.return_us+(r.button?2*e.poll_us+r.press_us:0);
            if(out>32||back>32||minimum>=r.budget_us){reject(MS::Range);continue;}
            remove_old_cache();
            if(cache.size()>=MAX_CACHE_RECORDS||!sessions.admit(r.session,now_ns(),false,session_protected)){reject(MS::QueueFull);continue;}
            if(r.flick())clear_mouse_steering();
            CachedCommand c;c.key=key;c.peer=from;c.movement=true;c.move_request=r;
            mover.start(r,e,admitted_at,steps);c.move_ack=mover.ack();cache.push_back(c);
            sessions.accept(r.session,r.command,now_ns());owner=from;owned=true;last=Clock::now();tracked_generation=e.generation;
            send_cached(cache.back(),cache.back().status);continue;
        }
        if(n>=4&&!std::memcmp(data,"UPC1",4)) {
            click_protocol::Request request;
            if(!click_protocol::parse(data,size_t(n),request)) {
                Key key{};if(n>=24)key={click_protocol::get64(data+8),click_protocol::get64(data+16)};
                uint8_t version=n>4&&data[4]==click_protocol::VERSION2?click_protocol::VERSION2:click_protocol::VERSION1;
                send_ack(from,key,n>6?data[6]:0,click_protocol::Status::Invalid,0,0,version);continue;
            }
            Key key{request.session,request.command};
            if(owned&&!same_peer(owner,from)) {
                send_ack(from,key,request.button,click_protocol::Status::Busy,0,0,request.version);continue;
            }
            if(auto* prior=find_cache(key)) {
                if(prior->movement||!same_request(prior->request,request)) {
                    send_ack(from,key,request.button,click_protocol::Status::Invalid,0,0,request.version);continue;
                }
                owner=from;owned=true;last=Clock::now();
                prior->peer=from;
                send_ack(from,prior->key,prior->button,prior->terminal?prior->status:click_protocol::Status::Duplicate,
                         prior->accepted,prior->completed,prior->request.version);continue;
            }
            uint64_t request_now=now_ns();
            if(sessions.stale(request.session,request.command,request_now)) {
                send_ack(from,key,request.button,click_protocol::Status::StaleCommand,0,0,request.version);continue;
            }
            auto e=endpoint_snapshot();
            if(request.operation==click_protocol::Operation::Schedule) {
                if(mover.active()){send_ack(from,key,request.button,click_protocol::Status::Busy,0,0,request.version);continue;}
                if(!e.ready){send_ack(from,key,request.button,click_protocol::Status::NotReady,0,0,request.version);continue;}
                if(request.button<1||request.button>8||!(e.supported&(1u<<(request.button-1)))) {
                    send_ack(from,key,request.button,click_protocol::Status::UnsupportedButton,0,0,request.version);continue;
                }
                uint64_t minimum_interval=uint64_t(request.press_us)+uint64_t(e.poll_us);
                bool invalid=!request.count||request.count>10000||request.press_us<e.poll_us||
                    request.press_us>5000000||request.interval_us>60000000;
                if(request.version==click_protocol::VERSION1&&request.interval_us<minimum_interval)invalid=true;
                if(invalid) {
                    send_ack(from,key,request.button,click_protocol::Status::Invalid,0,0,request.version);continue;
                }
                uint8_t bit=uint8_t(1u<<(request.button-1));
                if((e.physical|persistent_buttons)&bit) {
                    send_ack(from,key,request.button,click_protocol::Status::ButtonActive,0,0,request.version);continue;
                }
                if(work.size()>=MAX_CLICK_COMMANDS) {
                    send_ack(from,key,request.button,click_protocol::Status::QueueFull,0,0,request.version);continue;
                }
                remove_old_cache();
                if(cache.size()>=MAX_CACHE_RECORDS||
                   !sessions.admit(request.session,request_now,false,session_protected)) {
                    send_ack(from,key,request.button,click_protocol::Status::QueueFull,0,0,request.version);continue;
                }
                auto* record=accept_record(request,from,request.count);
                if(!record){send_ack(from,key,request.button,click_protocol::Status::QueueFull,0,0,request.version);continue;}
                sessions.accept(request.session,request.command,request_now);
                ClickWork click;click.key=key;click.button=request.button;click.count=request.count;
                click.press_us=request.press_us;click.interval_us=request.interval_us;click.due_ns=now_ns();
                click.version=request.version;click.binary=true;
                work.push_back(click);accepted_total+=request.count;
                owner=from;owned=true;last=Clock::now();tracked_generation=e.generation;
                send_cached(*record,click_protocol::Status::Accepted);continue;
            }
            remove_old_cache();
            if(cache.size()>=MAX_CACHE_RECORDS||
               !sessions.admit(request.session,request_now,true,session_protected)) {
                send_ack(from,key,0,click_protocol::Status::QueueFull,0,0,request.version);continue;
            }
            auto* record=accept_record(request,from,0);
            if(!record){send_ack(from,key,0,click_protocol::Status::QueueFull,0,0,request.version);continue;}
            sessions.accept(request.session,request.command,request_now);
            owner=from;owned=true;last=Clock::now();
            send_cached(*record,click_protocol::Status::Accepted);begin_reset(true,key);continue;
        }

        std::string text(reinterpret_cast<char*>(data),n);
        while(!text.empty()&&(text.back()=='\n'||text.back()=='\r'))text.pop_back();
        if(text=="+state"){reply(mouse_state_text());continue;}
        if(owned&&!same_peer(owner,from)){reply("busy");continue;}

        if(n==16&&!std::memcmp(data,"UPX1",4)) {
            uint32_t sequence=read_be32(data+4);uint64_t packet_now=now_ns();
            upx_replay::Peer movement_peer{from.sin_addr.s_addr,from.sin_port};
            if(data[15]||movement_replay.stale(movement_peer,sequence,packet_now))continue;
            MouseCommand command;command.x=read_i16(data+8);command.y=read_i16(data+10);
            command.wheel=data[12]<128?data[12]:int(data[12])-256;
            command.pan=data[13]<128?data[13]:int(data[13])-256;uint8_t next=data[14];
            auto e=endpoint_snapshot();if(!e.ready||next&~e.supported)continue;
            if(mover.active()){
                if(!command.x&&!command.y&&!command.wheel&&!command.pan&&!next){owner=from;owned=true;last=Clock::now();}
                continue;
            }
            bool transition=next!=persistent_buttons;bool movement=command.x||command.y;
            EnqueueResult result=EnqueueResult::Ok;
            if(transition||movement||command.wheel||command.pan)
                result=enqueue_report(command,next,scheduled_buttons,transition?REPORT_PERSISTENT:REPORT_MOVEMENT,
                    !transition&&movement&&!command.wheel&&!command.pan);
            if(result==EnqueueResult::Ok) {
                persistent_buttons=next;movement_replay.accept(movement_peer,sequence,packet_now);
                owner=from;owned=true;last=Clock::now();tracked_generation=e.generation;
            }
            continue;
        }

        if(text.rfind("km.",0)==0)text=text.substr(2);
        if(!text.empty()&&text[0]=='.') {
            auto at=text.find('(');if(at==std::string::npos||text.back()!=')'){reply("error syntax");continue;}
            text="+"+text.substr(1,at-1)+" "+text.substr(at+1,text.size()-at-2);std::replace(text.begin(),text.end(),',',' ');
        }
        std::istringstream stream(text);std::string command_name,extra;stream>>command_name;
        if(command_name=="+release") {
            if(stream>>extra){reply("error command");continue;}
            begin_reset(false,{});owner=from;owned=true;last=Clock::now();reply("ok");continue;
        }
        if(mover.active()){reply("busy");continue;}
        MouseCommand command;int button=1,value=0;bool valid=false,click=false;uint8_t next=persistent_buttons;
        if(command_name=="+move")valid=bool(stream>>command.x>>command.y);
        else if(command_name=="+wheel")valid=bool(stream>>command.wheel);
        else if(command_name=="+pan")valid=bool(stream>>command.pan);
        else if(command_name=="+mousedown"||command_name=="+mouseup"||command_name=="+click") {
            stream>>std::ws;if(stream.eof())stream.clear();else if(!(stream>>button)){reply("error button");continue;}
            valid=button>=1&&button<=8;click=command_name=="+click";
            if(valid&&!click)next=command_name=="+mousedown"?uint8_t(next|(1u<<(button-1))):uint8_t(next&~(1u<<(button-1)));
        } else {
            const char* names[]={"+left","+right","+middle","+side1","+side2"};
            for(int i=0;i<5;++i)if(command_name==names[i]) {
                valid=bool(stream>>value)&&(value==0||value==1);button=i+1;
                if(valid)next=uint8_t((next&~(1u<<i))|(unsigned(value)<<i));
            }
        }
        if(stream>>extra)valid=false;if(!valid){reply("error command");continue;}
        auto e=endpoint_snapshot();if(!e.ready){reply("error not_ready_range_or_queue_full");continue;}
        if(button<1||button>8||(next&~e.supported)||(click&&!(e.supported&(1u<<(button-1))))) {
            reply("error button");continue;
        }
        if(click) {
            uint8_t bit=uint8_t(1u<<(button-1));
            if((e.physical|persistent_buttons)&bit){reply("error button_active");continue;}
            if(work.size()>=MAX_CLICK_COMMANDS){reply("error queue_full");continue;}
            ClickWork operation;operation.button=button;operation.count=1;
            operation.press_us=std::max<uint32_t>(10000,e.poll_us);
            operation.interval_us=operation.press_us+e.poll_us;operation.due_ns=now_ns();work.push_back(operation);
            owner=from;owned=true;last=Clock::now();tracked_generation=e.generation;reply("ok");continue;
        }
        bool transition=next!=persistent_buttons;
        auto result=enqueue_report(command,next,scheduled_buttons,transition?REPORT_PERSISTENT:REPORT_MOVEMENT,false);
        if(result!=EnqueueResult::Ok){reply("error not_ready_range_or_queue_full");continue;}
        persistent_buttons=next;owner=from;owned=true;last=Clock::now();tracked_generation=e.generation;reply("ok");
    }
    mover.stop(move_protocol::Status::Cancelled,now_ns());sync_move();
    cancel_work();persistent_buttons=scheduled_buttons=0;clear_synthetic_state();
    enqueue_report(MouseCommand{},0,0,REPORT_RELEASE_ALL,false);
    running=false;
}
