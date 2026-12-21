#include "mouse_mixer.h"
#ifdef MOUSE_MIXER_TEST_STUBS
#include "tests/mixer_test_stubs.h"
#else
#include "host-raw-gadget.h"
#endif
#include "usb_capture.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <optional>

namespace {
using Clock=std::chrono::steady_clock;
constexpr size_t MAX_SYNTHETIC_ITEMS=8;
constexpr size_t MAX_WRITER_EVENTS=32;
constexpr size_t MAX_RESIDENCE_SAMPLES=1024;
#ifdef MOUSE_MIXER_TEST_STUBS
uint64_t (*test_clock)()=nullptr;
#endif

uint64_t monotonic_ns() {
#ifdef MOUSE_MIXER_TEST_STUBS
    if(test_clock)return test_clock();
#endif
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}
uint32_t saturate32(uint64_t value) {
    return uint32_t(std::min<uint64_t>(value,std::numeric_limits<uint32_t>::max()));
}
uint16_t saturate16(size_t value) {
    return uint16_t(std::min<size_t>(value,std::numeric_limits<uint16_t>::max()));
}
int64_t saturating_add(int64_t value,int delta) {
    const int64_t change=delta;
    if(change>0&&value>std::numeric_limits<int64_t>::max()-change)return std::numeric_limits<int64_t>::max();
    if(change<0&&value<std::numeric_limits<int64_t>::min()-change)return std::numeric_limits<int64_t>::min();
    return value+delta;
}
bool no_motion(const MouseCommand& command) {
    return !command.x&&!command.y&&!command.wheel&&!command.pan;
}

struct SyntheticItem {
    uint64_t id=0,generation=0,deadline_ns=0,physical_barrier=0;
    uint64_t session=0,command_id=0,guard_activity=UINT64_MAX;
    uint32_t click_index=0;
    MouseCommand remaining;
    uint8_t persistent=0,scheduled=0,click_button=0;
    ReportKind kind=REPORT_NONE;
    bool latest=false,buttons_committed=false;
};

struct PhysicalHistory {
    struct Bin {
        uint64_t tick = 0;
        int64_t x = 0, y = 0;
    };
    std::array<Bin, mouse_history::samples + 1> bins{};
    uint64_t first = UINT64_MAX;

    void record(uint64_t stamp, int x, int y) {
        const auto tick = stamp / mouse_history::tick_ns;
        // Start at the first complete millisecond after the endpoint is ready.
        if (first == UINT64_MAX)
            first = tick + 1;
        if (!x && !y)
            return;
        auto& bin = bins[tick % bins.size()];
        if (bin.tick != tick)
            bin = {tick, 0, 0};
        bin.x += x;
        bin.y += y;
    }

    bool copy(uint64_t stamp, mouse_history::Reply& reply) const {
        const auto end = stamp / mouse_history::tick_ns;
        if (end < mouse_history::samples || end - mouse_history::samples < first)
            return false;
        reply.end_ms = end;
        for (size_t i = 0; i < mouse_history::samples; ++i) {
            const auto tick = end - mouse_history::samples + i;
            const auto& bin = bins[tick % bins.size()];
            if (bin.tick != tick) {
                reply.trace[i] = {};
                continue;
            }
            if (bin.x < INT16_MIN || bin.x > INT16_MAX || bin.y < INT16_MIN || bin.y > INT16_MAX)
                return false;
            reply.trace[i] = {int(bin.x), int(bin.y)};
        }
        return true;
    }
};

struct ActiveSteering {
    uint64_t received_ns, expires_ms;
    double aim_x, aim_y, radius, tangent=0;
    mouse_history::SteeringMode mode;
    double unit_x=0,unit_y=0;
};
struct Guidance {
    std::optional<mouse_guidance::Plan> plan;
    uint64_t session=0,engagement=0,received_ns=0,last_idle_ns=0;
    double unit_x=0,unit_y=0,cone_slope=0,outward=0,residual_x=0,residual_y=0;
    double centered_x=0,centered_y=0;
    uint8_t activation=0;
    bool yielded=false,idle_pending=false;
};
struct Endpoint {
    thread_info* info=nullptr;
    int interface_number=0;
    MouseProfile profile;
    uint64_t layout=0;
    uint8_t supported=0;
    std::vector<uint8_t> latest,submitted_template;
    std::deque<SyntheticItem> synthetic;
    std::deque<uint64_t> residence_ns;
    PhysicalHistory physical_history;
    std::optional<ActiveSteering> steering;
    Guidance guidance;
    uint64_t steering_abort_ms=0;
    uint8_t physical_buttons=0,submitted_physical_buttons=0;
    uint8_t persistent_buttons=0,scheduled_buttons=0;
    int physical_dx=0,physical_dy=0;
    int hand_dx=0,hand_dy=0;
    int64_t cumulative_x=0,cumulative_y=0;
    uint64_t generation=0,instance=0,next_item=1,physical_barrier=0,last_motion_ns=0;
    uint64_t physical_received=0,physical_submitted=0,superseded=0,writer_failures=0,activity=0;
    uint8_t physical_successes_since_standalone=0;
    bool inflight=false;
    uint64_t inflight_id=0;
};

std::mutex registry_mutex;
uint64_t next_generation=0;
uint64_t next_endpoint_instance=0;
std::map<int,Endpoint> endpoints;
std::map<int,std::vector<MouseProfile>> descriptors;
std::map<int,std::vector<MouseProfile>> report_descriptors;
std::map<int,bool> boot_protocol;
int selected=-1;

std::mutex event_mutex;
std::deque<WriterEvent> writer_events;
bool writer_overflow=false;

std::mutex scheduler_mutex;
std::weak_ptr<const std::function<void()>> scheduler_wake;

// Declare before taking a mixer lock so every notification runs after unlocking.
struct WakeScheduler {
    bool changed = true;

    ~WakeScheduler() {
        if(!changed)return;
        std::shared_ptr<const std::function<void()>> wake;
        {
            std::lock_guard<std::mutex> lock(scheduler_mutex);
            wake=scheduler_wake.lock();
        }
        if(wake)(*wake)();
    }
};

void update_pending(Endpoint& endpoint) {
    if(endpoint.info&&endpoint.info->mouse_synthetic_pending)
        endpoint.info->mouse_synthetic_pending->store(
            !endpoint.synthetic.empty()||endpoint.guidance.idle_pending,std::memory_order_release);
}
void cache_layout(Endpoint& endpoint,const MouseProfile& profile) {
    // Stable layout fingerprint, independent of process/generation numbers.
    uint64_t layout=1469598103934665603ull;
    auto hash=[&](uint64_t n){for(int i=0;i<8;++i){layout^=uint8_t(n);layout*=1099511628211ull;n>>=8;}};
    hash(profile.id);hash(profile.size);
    auto field=[&](const HidField& f){hash(f.offset);hash(f.bits);hash(uint32_t(f.minimum));hash(uint32_t(f.maximum));};
    field(profile.x);field(profile.y);field(profile.wheel);field(profile.pan);
    for(const auto& b:profile.buttons){hash(b.first);field(b.second);}
    endpoint.layout=layout?layout:1;
    endpoint.supported=0;
    for(const auto& button:profile.buttons)
        endpoint.supported|=uint8_t(1u<<(button.first-1));
}

MouseProfile* matching_profile(Endpoint& endpoint,const uint8_t* data,size_t size) {
    for(auto& profile:descriptors[endpoint.interface_number]) {
        if(profile.matches(data,size)&&(endpoint.latest.empty()||profile.id==endpoint.profile.id)) {
            if(!endpoint.layout)cache_layout(endpoint,profile);
            return &profile;
        }
    }
    return nullptr;
}

bool field_fits(const HidField& field,int physical,int synthetic) {
    if(!synthetic)return true;
    if(!field.bits)return false;
    int64_t result=int64_t(physical)+synthetic;
    return result>=field.minimum&&result<=field.maximum;
}
bool motion_fits(const MouseProfile& profile,const usb_raw_transfer_io& io,const MouseCommand& command) {
    return field_fits(profile.x,io.physical_x,command.x)&&
        field_fits(profile.y,io.physical_y,command.y)&&
        field_fits(profile.wheel,io.physical_wheel,command.wheel)&&
        field_fits(profile.pan,io.physical_pan,command.pan);
}
void apply_known_fields(const MouseProfile& profile,usb_raw_transfer_io& io,
                        int x,int y,int wheel,int pan,uint8_t buttons) {
    auto* bytes=reinterpret_cast<uint8_t*>(io.data);
    profile.x.put(bytes,x);profile.y.put(bytes,y);
    profile.wheel.put(bytes,wheel);profile.pan.put(bytes,pan);
    profile.put_buttons(bytes,buttons);
}
void describe_synthetic(Endpoint& endpoint,SyntheticItem& item,usb_raw_transfer_io& io,
                        const MouseCommand& applied,bool apply_buttons,bool standalone,bool competing) {
    io.mouse_managed=1;io.mouse_generation=endpoint.generation;io.synthetic_item_id=item.id;
    io.mouse_endpoint_instance=endpoint.instance;
    io.click_session=item.session;io.click_command=item.command_id;io.click_index=item.click_index;
    io.click_button=item.click_button;io.mouse_report_kind=item.kind;
    io.persistent_buttons=item.persistent;io.scheduled_buttons=item.scheduled;
    io.synthetic_x=applied.x;io.synthetic_y=applied.y;
    io.synthetic_wheel=applied.wheel;io.synthetic_pan=applied.pan;
    io.synthetic_apply_buttons=apply_buttons;io.mouse_standalone=standalone;
    io.mouse_competing_standalone=competing;
    if((item.kind==REPORT_CLICK_PRESS||item.kind==REPORT_TRANSACTION_PRESS)&&item.click_button) {
        uint8_t previously_visible=endpoint.submitted_physical_buttons|
            endpoint.persistent_buttons|endpoint.scheduled_buttons;
        io.click_blocked=(previously_visible&(1u<<(item.click_button-1)))!=0;
    }
    endpoint.inflight=true;endpoint.inflight_id=item.id;
}
void remove_finished_front(Endpoint& endpoint) {
    while(!endpoint.synthetic.empty()) {
        auto& item=endpoint.synthetic.front();
        if(no_motion(item.remaining)&&item.buttons_committed)endpoint.synthetic.pop_front();
        else break;
    }
    update_pending(endpoint);
}
double steering_bearing(const ActiveSteering& steering,int x,int y) {
    return std::atan2(steering.aim_x*y-steering.aim_y*x,steering.aim_x*x+steering.aim_y*y);
}

void abort_steering(Endpoint& endpoint,uint64_t now) {
    endpoint.steering.reset();
    endpoint.steering_abort_ms=now/mouse_history::tick_ns;
}

constexpr uint64_t guidance_idle_after_motion_ns=35'000'000,guidance_idle_period_ns=12'000'000;
constexpr double guidance_pull_counts=16;

void cancel_guidance(Endpoint& endpoint) {
    auto& guide=endpoint.guidance;
    guide.plan.reset();
    guide.residual_x=guide.residual_y=0;
    guide.centered_x=guide.centered_y=0;
    if(guide.idle_pending) {
        guide.idle_pending=false;
        update_pending(endpoint);
    }
}

void observe_guidance_input(Endpoint& endpoint,uint64_t now,int x,int y) {
    auto& guide=endpoint.guidance;
    if(guide.yielded)return;
    if(guide.activation&&!(endpoint.physical_buttons&guide.activation)) {
        guide.yielded=true;
        cancel_guidance(endpoint);
        return;
    }
    if(!guide.plan||(!x&&!y))return;
    if(guide.idle_pending) {
        guide.idle_pending=false;
        update_pending(endpoint);
    }
    if(now>guide.plan->expires_ns&&now-guide.plan->expires_ns>mouse_guidance::lifetime_ns)return;
    // The raw hand displacement counts even if this report is later coalesced or attenuated.
    guide.centered_x+=x;guide.centered_y+=y;
    if(guide.unit_x||guide.unit_y) {
        const double inward=guide.centered_x*guide.unit_x+guide.centered_y*guide.unit_y;
        guide.outward=std::max(0.,guide.outward-inward);
        guide.centered_x=guide.centered_y=0;
    }
    if(guide.outward+std::hypot(guide.centered_x,guide.centered_y)>=guidance_pull_counts) {
        guide.yielded=true;
        cancel_guidance(endpoint);
    }
}

void guide_physical(Endpoint& endpoint,const usb_raw_transfer_io& io,uint64_t now,int& x,int& y) {
    auto& guide=endpoint.guidance;
    if(!guide.plan||now>=guide.plan->expires_ns||io.physical_queued_ns<guide.received_ns)
        return;
    const auto& a=guide.plan->advice;
    const double inward=x*guide.unit_x+y*guide.unit_y;
    double change=0;
    if(inward>0&&a.approach) {
        const double miss=std::abs(y*guide.unit_x-x*guide.unit_y)*guide.cone_slope-inward;
        change=std::clamp(miss,0.,std::hypot(x,y)*a.approach/100);
    } else if(inward<0&&a.hold) {
        change=-inward*a.hold/100;
    }
    if(!change) {
        guide.residual_x=guide.residual_y=0;
        return;
    }
    const double amount_x=change*guide.unit_x+guide.residual_x;
    const double amount_y=change*guide.unit_y+guide.residual_y;
    const double step_x=amount_x*guide.unit_x>0?std::round(amount_x):0;
    const double step_y=amount_y*guide.unit_y>0?std::round(amount_y):0;
    const double next_x=x+step_x,next_y=y+step_y;
    if(next_x<endpoint.profile.x.minimum||next_x>endpoint.profile.x.maximum||
       next_y<endpoint.profile.y.minimum||next_y>endpoint.profile.y.maximum||
       (inward<0&&next_x*guide.unit_x+next_y*guide.unit_y>=0)) {
        // A small outward report can round to zero. Pass it through in that case.
        guide.residual_x=guide.residual_y=0;
        return;
    }
    guide.residual_x=amount_x*guide.unit_x>0?amount_x-step_x:0;
    guide.residual_y=amount_y*guide.unit_y>0?amount_y-step_y:0;
    x=int(next_x);y=int(next_y);
}

bool take_idle_guidance(Endpoint& endpoint,uint64_t now,int& x,int& y) {
    auto& guide=endpoint.guidance;
    if(!guide.idle_pending)return false;
    guide.idle_pending=false;
    update_pending(endpoint);
    if(!guide.plan||now>=guide.plan->expires_ns||
       now-endpoint.last_motion_ns<guidance_idle_after_motion_ns||
       now-guide.last_idle_ns<guidance_idle_period_ns)
        return false;
    x=guide.plan->advice.idle_x;y=guide.plan->advice.idle_y;
    guide.last_idle_ns=now;
    return true;
}

bool prepare_standalone(Endpoint& endpoint,usb_raw_transfer_io& io) {
    const auto& base=endpoint.submitted_template.empty()?endpoint.latest:endpoint.submitted_template;
    if(base.empty())return false;
    io={};io.inner.ep=endpoint.info->ep_num;io.inner.length=endpoint.profile.size;
    std::memcpy(io.data,base.data(),base.size());
    for(const auto& field:endpoint.profile.relative)field.put(reinterpret_cast<uint8_t*>(io.data),0);
    return true;
}

void steer_physical(Endpoint& endpoint,const usb_raw_transfer_io& io,uint64_t now,int& x,int& y) {
    if(!endpoint.steering||(!x&&!y))
        return;
    const auto& steering=*endpoint.steering;
    if(now/mouse_history::tick_ns>=steering.expires_ms) {
        endpoint.steering.reset();
        return;
    }
    if(io.physical_queued_ns<steering.received_ns||
       now-io.physical_queued_ns>=mouse_history::steering_lifetime_ms*mouse_history::tick_ns)
        return;
    using Mode=mouse_history::SteeringMode;
    if(steering.mode==Mode::hold) {
        x=y=0;
        return;
    }
    // Rotate the same vector. Only HID integer quantization changes its length.
    double dx,dy;
    if(steering.mode==Mode::inner) {
        const auto magnitude=std::hypot(x,y);
        dx=std::round(steering.unit_x*magnitude);
        dy=std::round(steering.unit_y*magnitude);
    } else {
        const auto bearing=steering_bearing(steering,x,y);
        if(std::abs(bearing)>steering.radius) {
            abort_steering(endpoint,now);
            return;
        }
        const auto delta=std::clamp(steering.tangent-bearing,-steering.radius,steering.radius);
        const auto c=std::cos(delta),s=std::sin(delta);
        dx=std::round(x*c-y*s);
        dy=std::round(x*s+y*c);
    }
    if(dx>=endpoint.profile.x.minimum&&dx<=endpoint.profile.x.maximum&&
       dy>=endpoint.profile.y.minimum&&dy<=endpoint.profile.y.maximum) {
        x=int(dx);
        y=int(dy);
    }
}

void expire_front(Endpoint& endpoint,uint64_t now) {
    while(!endpoint.synthetic.empty()) {
        auto& item=endpoint.synthetic.front();
        if(item.deadline_ns&&now>item.deadline_ns) {
            item.remaining.x=item.remaining.y=item.remaining.wheel=item.remaining.pan=0;
        }
        bool needs_buttons=!item.buttons_committed&&
            (item.persistent!=endpoint.persistent_buttons||item.scheduled!=endpoint.scheduled_buttons||
             item.kind==REPORT_RELEASE_ALL||item.kind>=REPORT_TRANSACTION_OUT);
        if(no_motion(item.remaining)&&!needs_buttons)endpoint.synthetic.pop_front();
        else break;
    }
    update_pending(endpoint);
}

// Caller holds registry_mutex. Invalidate synthetic state encoded for the prior layout.
void invalidate_interface(int number) {
    for(auto& pair:endpoints)if(pair.second.interface_number==number) {
        auto& endpoint=pair.second;
        endpoint.latest.clear();endpoint.submitted_template.clear();endpoint.synthetic.clear();
        endpoint.layout=0;endpoint.supported=0;endpoint.physical_history={};
        endpoint.hand_dx=endpoint.hand_dy=0;
        abort_steering(endpoint,monotonic_ns());
        endpoint.guidance={};
        endpoint.persistent_buttons=endpoint.scheduled_buttons=0;
        endpoint.inflight=false;endpoint.inflight_id=0;endpoint.generation=++next_generation;
        update_pending(endpoint);if(endpoint.info)endpoint.info->data_cond->notify_all();
    }
}
}

std::shared_ptr<const std::function<void()>> subscribe_mouse_scheduler(std::function<void()> wake) {
    auto subscription=std::make_shared<const std::function<void()>>(std::move(wake));
    std::lock_guard<std::mutex> lock(scheduler_mutex);
    scheduler_wake=subscription;
    return subscription;
}

void learn_mouse_descriptor(int number,const uint8_t* data,unsigned length) {
    auto profiles=parse_mouse_descriptor(data,length);
    WakeScheduler wake{false};
    std::lock_guard<std::mutex> lock(registry_mutex);
    report_descriptors[number]=profiles;
    if(!boot_protocol[number]){descriptors[number]=std::move(profiles);invalidate_interface(number);wake.changed=true;}
}
void set_mouse_protocol(int number,bool boot) {
    WakeScheduler wake;
    std::lock_guard<std::mutex> lock(registry_mutex);boot_protocol[number]=boot;
    if(boot) {
        MouseProfile profile;profile.size=3;profile.x={8,8,-127,127};profile.y={16,8,-127,127};
        profile.relative={profile.x,profile.y};
        for(int i=0;i<3;++i)profile.buttons[i+1]={i,1,0,1};
        descriptors[number]={profile};
    } else descriptors[number]=report_descriptors[number];
    invalidate_interface(number);
}
void register_mouse_endpoint(thread_info* info,int number) {
    WakeScheduler wake;
    std::lock_guard<std::mutex> lock(registry_mutex);Endpoint endpoint;
    endpoint.info=info;endpoint.interface_number=number;endpoint.generation=++next_generation;
    endpoint.instance=++next_endpoint_instance;
    if(!info->mouse_poll_interval_us)info->mouse_poll_interval_us=1000;
    info->mouse_endpoint=true;
    if(info->mouse_synthetic_pending)info->mouse_synthetic_pending->store(false,std::memory_order_release);
    endpoints[info->endpoint.bEndpointAddress]=std::move(endpoint);
}
void unregister_mouse_endpoint(thread_info* info) {
    WakeScheduler wake;
    std::lock_guard<std::mutex> lock(registry_mutex);int address=info->endpoint.bEndpointAddress;
    auto found=endpoints.find(address);
    if(found!=endpoints.end()) {
        found->second.synthetic.clear();found->second.persistent_buttons=found->second.scheduled_buttons=0;
        update_pending(found->second);endpoints.erase(found);++next_generation;
    }
    info->mouse_endpoint=false;
    if(info->mouse_synthetic_pending)info->mouse_synthetic_pending->store(false,std::memory_order_release);
    if(selected==address)selected=-1;
}

void queue_physical_mouse_report(uint8_t address,usb_raw_transfer_io& io) {
    WakeScheduler wake{false};
    std::lock_guard<std::mutex> lock(registry_mutex);auto found=endpoints.find(address);
    if(found==endpoints.end())return;
    auto& endpoint=found->second;auto* bytes=reinterpret_cast<uint8_t*>(io.data);
    io.mouse_managed=1;io.mouse_physical=1;io.physical_queued_ns=monotonic_ns();
    io.mouse_generation=endpoint.generation;io.mouse_endpoint_instance=endpoint.instance;++endpoint.physical_barrier;
    auto* profile=matching_profile(endpoint,bytes,io.inner.length);
    if(!profile)return;
    if(endpoint.latest.empty()) {
        wake.changed=true;endpoint.profile=*profile;capture_report(address,endpoint.interface_number,bytes,io.inner.length);
    }
    endpoint.latest.assign(bytes,bytes+io.inner.length);io.mouse_physical_match=1;
    io.physical_buttons=profile->button_mask(bytes);io.physical_x=profile->x.get(bytes);io.physical_y=profile->y.get(bytes);
    io.physical_wheel=profile->wheel.get(bytes);io.physical_pan=profile->pan.get(bytes);
    endpoint.physical_history.record(io.physical_queued_ns,io.physical_x,io.physical_y);
    if(io.physical_x||io.physical_y||io.physical_wheel||io.physical_pan||endpoint.physical_buttons!=io.physical_buttons) {
        ++endpoint.activity;wake.changed=true;
    }
    endpoint.physical_buttons=io.physical_buttons;endpoint.physical_dx=io.physical_x;endpoint.physical_dy=io.physical_y;
    endpoint.cumulative_x=saturating_add(endpoint.cumulative_x,io.physical_x);
    endpoint.cumulative_y=saturating_add(endpoint.cumulative_y,io.physical_y);
    if(io.physical_x||io.physical_y) {
        endpoint.last_motion_ns=io.physical_queued_ns;
        endpoint.hand_dx=io.physical_x;endpoint.hand_dy=io.physical_y;
        if(endpoint.steering&&endpoint.steering->mode==mouse_history::SteeringMode::directional&&
           std::abs(steering_bearing(*endpoint.steering,io.physical_x,io.physical_y))>
               endpoint.steering->radius)
            abort_steering(endpoint,io.physical_queued_ns);
    }
    observe_guidance_input(endpoint,io.physical_queued_ns,io.physical_x,io.physical_y);
    ++endpoint.physical_received;if(selected<0){selected=address;wake.changed=true;}
}

void seed_mouse_report(uint8_t address,usb_raw_transfer_io& io) {
    WakeScheduler wake{false};
    std::lock_guard<std::mutex> lock(registry_mutex);auto found=endpoints.find(address);
    if(found==endpoints.end())return;
    auto& endpoint=found->second;auto* bytes=reinterpret_cast<uint8_t*>(io.data);
    auto* profile=matching_profile(endpoint,bytes,io.inner.length);if(!profile)return;
    wake.changed=true;endpoint.profile=*profile;endpoint.latest.assign(bytes,bytes+io.inner.length);
    for(const auto& field:endpoint.profile.relative)field.put(endpoint.latest.data(),0);
    endpoint.profile.put_buttons(endpoint.latest.data(),0);endpoint.submitted_template=endpoint.latest;
    std::memcpy(io.data,endpoint.latest.data(),endpoint.latest.size());endpoint.physical_buttons=0;
    endpoint.submitted_physical_buttons=0;if(selected<0)selected=address;
}

EndpointSnapshot endpoint_snapshot() {
    std::lock_guard<std::mutex> lock(registry_mutex);EndpointSnapshot snapshot;
    snapshot.generation=next_generation;snapshot.snapshot_ns=monotonic_ns();
    auto found=endpoints.find(selected);if(found==endpoints.end()||found->second.latest.empty())return snapshot;
    auto& endpoint=found->second;snapshot.ready=true;snapshot.physical=endpoint.physical_buttons;
    snapshot.persistent=endpoint.persistent_buttons;snapshot.scheduled=endpoint.scheduled_buttons;
    snapshot.xmin=endpoint.profile.x.minimum;snapshot.xmax=endpoint.profile.x.maximum;
    snapshot.activity=endpoint.activity;
    snapshot.layout=endpoint.layout;snapshot.supported=endpoint.supported;
    snapshot.ymin=endpoint.profile.y.minimum;snapshot.ymax=endpoint.profile.y.maximum;
    snapshot.physical_dx=endpoint.physical_dx;snapshot.physical_dy=endpoint.physical_dy;
    snapshot.poll_us=std::max<uint32_t>(1,endpoint.info->mouse_poll_interval_us);snapshot.generation=endpoint.generation;
    snapshot.physical_received=saturate32(endpoint.physical_received);
    snapshot.physical_submitted=saturate32(endpoint.physical_submitted);
    snapshot.synthetic_pending=saturate16(endpoint.synthetic.size());snapshot.superseded=saturate32(endpoint.superseded);
    snapshot.writer_failures=saturate32(endpoint.writer_failures);snapshot.cumulative_x=endpoint.cumulative_x;
    snapshot.cumulative_y=endpoint.cumulative_y;snapshot.last_motion_ns=endpoint.last_motion_ns;
    if(endpoint.last_motion_ns&&snapshot.snapshot_ns>=endpoint.last_motion_ns)
        snapshot.physical_age_us=saturate32((snapshot.snapshot_ns-endpoint.last_motion_ns)/1000);
    if(endpoint.info&&endpoint.info->data_queue&&endpoint.info->data_mutex) {
        std::lock_guard<std::mutex> queue_lock(*endpoint.info->data_mutex);
        snapshot.output_queue=saturate16(endpoint.info->data_queue->size());
    }
    return snapshot;
}

bool physical_mouse_history(mouse_history::Reply& reply) {
    std::lock_guard<std::mutex> lock(registry_mutex);
    const auto found=endpoints.find(selected);
    if(found==endpoints.end()||found->second.latest.empty()||
       found->second.info->mouse_poll_interval_us>1000)return false;
    reply.generation=found->second.generation;
    return found->second.physical_history.copy(monotonic_ns(),reply);
}

bool set_mouse_steering(const mouse_history::Steering& plan) {
    std::lock_guard<std::mutex> lock(registry_mutex);
    const auto found=endpoints.find(selected);
    if(found==endpoints.end()||found->second.generation!=plan.generation)
        return false;
    auto& endpoint=found->second;
    const auto now=monotonic_ns();
    if(!plan.angle_cdeg) {
        abort_steering(endpoint,now);
        return true;
    }
    const auto now_ms=now/mouse_history::tick_ns;
    if(endpoint.latest.empty()||!endpoint.synthetic.empty()||endpoint.info->mouse_poll_interval_us>1000||
       plan.sample_ms>now_ms||plan.sample_ms<=endpoint.steering_abort_ms||plan.expires_ms<=now_ms)
        return false;
    using Mode=mouse_history::SteeringMode;
    constexpr double radians_per_centidegree=3.14159265358979323846/18000;
    const auto radius=plan.angle_cdeg*radians_per_centidegree;
    ActiveSteering steering{now,plan.expires_ms,double(plan.aim[0]),double(plan.aim[1]),radius,0,plan.mode};
    if(plan.mode==Mode::directional) {
        if(!endpoint.last_motion_ns||now-endpoint.last_motion_ns>6*mouse_history::tick_ns||
           (!endpoint.hand_dx&&!endpoint.hand_dy))
            return false;
        const bool engaged=endpoint.steering&&endpoint.steering->mode==Mode::directional&&
                           endpoint.steering->expires_ms>now_ms;
        // A narrower entry cone leaves a little room before the configured exit angle.
        if(std::abs(steering_bearing(steering,endpoint.hand_dx,endpoint.hand_dy))>radius*(engaged?1:.9)) {
            abort_steering(endpoint,now);
            return false;
        }
        steering.tangent=std::clamp(steering_bearing(steering,plan.tangent[0],plan.tangent[1]),-radius,radius);
    } else if(plan.mode==Mode::inner) {
        const auto length=std::hypot(plan.tangent[0],plan.tangent[1]);
        if(!length)
            return false;
        steering.unit_x=plan.tangent[0]/length;
        steering.unit_y=plan.tangent[1]/length;
    }
    cancel_guidance(endpoint);
    endpoint.steering=steering;
    return true;
}

void clear_mouse_steering() {
    std::lock_guard<std::mutex> lock(registry_mutex);
    const auto found=endpoints.find(selected);
    if(found!=endpoints.end()&&found->second.steering)
        abort_steering(found->second,monotonic_ns());
}

bool set_mouse_guidance(const mouse_guidance::Plan& plan) {
    std::lock_guard<std::mutex> lock(registry_mutex);
    const auto found=endpoints.find(selected);
    if(found==endpoints.end()||found->second.generation!=plan.generation)return false;
    auto& endpoint=found->second;
    auto& guide=endpoint.guidance;
    if(!plan.engagement) {
        if(guide.session==plan.session)cancel_guidance(endpoint);
        return true;
    }
    const auto now=monotonic_ns();
    if(endpoint.latest.empty()||!endpoint.synthetic.empty()||plan.expires_ns<=now||
       plan.expires_ns-now>mouse_guidance::lifetime_ns)
        return false;
    if(guide.session!=plan.session||guide.engagement!=plan.engagement) {
        if(guide.session==plan.session&&plan.engagement<guide.engagement)return false;
        guide.session=plan.session;guide.engagement=plan.engagement;
        guide.yielded=false;guide.outward=0;
        cancel_guidance(endpoint);
    }
    guide.activation=plan.activation;
    if(guide.activation&&!(endpoint.physical_buttons&guide.activation)) {
        guide.yielded=true;
        cancel_guidance(endpoint);
    }
    if(guide.yielded)return true;
    if(endpoint.steering)abort_steering(endpoint,now);
    guide.plan=plan;guide.received_ns=now;
    const auto& a=plan.advice;
    const double magnitude=std::hypot(a.x,a.y);
    guide.unit_x=magnitude?a.x/magnitude:0;
    guide.unit_y=magnitude?a.y/magnitude:0;
    const double cone=double(a.cone_sin)/mouse_guidance::cone_scale;
    guide.cone_slope=std::sqrt(std::max(0.,1-cone*cone))/cone;
    guide.idle_pending=(a.idle_x||a.idle_y)&&
        now-endpoint.last_motion_ns>=guidance_idle_after_motion_ns&&
        now-guide.last_idle_ns>=guidance_idle_period_ns&&
        a.idle_x>=endpoint.profile.x.minimum&&a.idle_x<=endpoint.profile.x.maximum&&
        a.idle_y>=endpoint.profile.y.minimum&&a.idle_y<=endpoint.profile.y.maximum;
    if(guide.idle_pending) {
        {
            // Publish the new work under the same lock as the writer's wait predicate.
            std::lock_guard<std::mutex> queue_lock(*endpoint.info->data_mutex);
            update_pending(endpoint);
        }
        endpoint.info->data_cond->notify_all();
    } else {
        update_pending(endpoint);
    }
    return true;
}

void clear_mouse_guidance() {
    std::lock_guard<std::mutex> lock(registry_mutex);
    const auto found=endpoints.find(selected);
    if(found==endpoints.end())return;
    auto& endpoint=found->second;
    endpoint.guidance={};
    update_pending(endpoint);
}

uint64_t mouse_residence_p99_ns() {
    std::array<uint64_t,MAX_RESIDENCE_SAMPLES> samples;
    size_t count;
    {
        std::lock_guard<std::mutex> lock(registry_mutex);
        const auto found=endpoints.find(selected);
        if(found==endpoints.end()||found->second.latest.empty())return 0;
        const auto& history=found->second.residence_ns;
        count=history.size();
        std::copy(history.begin(),history.end(),samples.begin());
    }
    if(!count)return 0;
    const size_t index=(count*99+99)/100-1;
    std::nth_element(samples.begin(),samples.begin()+index,samples.begin()+count);
    return samples[index];
}

std::string mouse_state_text() {
    auto snapshot=endpoint_snapshot();if(!snapshot.ready)return "not_ready";
    uint8_t synthetic=snapshot.persistent|snapshot.scheduled;
    return "state "+std::to_string(snapshot.physical)+" "+std::to_string(synthetic)+" "+
        std::to_string(snapshot.physical|synthetic)+" "+std::to_string(snapshot.xmin)+" "+
        std::to_string(snapshot.xmax)+" "+std::to_string(snapshot.ymin)+" "+std::to_string(snapshot.ymax);
}

EnqueueResult enqueue_report(MouseCommand command,uint8_t persistent,uint8_t scheduled,
                             ReportKind kind,bool latest,uint64_t session,uint64_t command_id,
                             uint32_t click_index,uint8_t click_button,uint64_t expected_activity,uint64_t expected_generation) {
    std::lock_guard<std::mutex> lock(registry_mutex);auto found=endpoints.find(selected);
    if(found==endpoints.end()||found->second.latest.empty())return EnqueueResult::NotReady;
    auto& endpoint=found->second;
    if((expected_generation&&endpoint.generation!=expected_generation)||
       (expected_activity!=UINT64_MAX&&endpoint.activity!=expected_activity))return EnqueueResult::NotReady;
    command.buttons=persistent|scheduled;
    if(!first_mouse_report(endpoint.profile,command))return EnqueueResult::Unsupported;
    if(latest)while(!endpoint.synthetic.empty()) {
        const auto& tail=endpoint.synthetic.back();
        if((endpoint.inflight&&tail.id==endpoint.inflight_id)||!tail.latest||tail.kind!=REPORT_MOVEMENT||
           tail.persistent!=persistent||tail.physical_barrier!=endpoint.physical_barrier)break;
        endpoint.synthetic.pop_back();++endpoint.superseded;
    }
    if(endpoint.synthetic.size()>=MAX_SYNTHETIC_ITEMS)return EnqueueResult::QueueFull;
    if(endpoint.steering)abort_steering(endpoint,monotonic_ns());
    cancel_guidance(endpoint);
    SyntheticItem item;item.id=endpoint.next_item++;item.generation=endpoint.generation;
    item.deadline_ns=latest?monotonic_ns()+25000000:0;
    item.physical_barrier=endpoint.physical_barrier;
    item.session=session;item.command_id=command_id;item.click_index=click_index;item.remaining=command;
    item.persistent=persistent;item.scheduled=scheduled;item.click_button=click_button;
    item.guard_activity=expected_activity;item.kind=kind;item.latest=latest;endpoint.synthetic.push_back(item);
    {
        // Serialize publication with the writer's check and transition to sleep.
        // Keep the registry -> data lock order used by take_mouse_report.
        std::lock_guard<std::mutex> queue_lock(*endpoint.info->data_mutex);
        update_pending(endpoint);
    }
    endpoint.info->data_cond->notify_all();return EnqueueResult::Ok;
}

EndpointSnapshot clear_synthetic_state() {
    std::lock_guard<std::mutex> lock(registry_mutex);EndpointSnapshot result;
    result.generation=next_generation;result.snapshot_ns=monotonic_ns();auto found=endpoints.find(selected);
    if(found==endpoints.end())return result;
    auto& endpoint=found->second;endpoint.synthetic.clear();endpoint.inflight=false;endpoint.inflight_id=0;
    abort_steering(endpoint,result.snapshot_ns);
    cancel_guidance(endpoint);
    // The scheduler clears desired state immediately. These masks describe the last
    // successful USB write and become zero only when the final release completes.
    update_pending(endpoint);endpoint.info->data_cond->notify_all();result.ready=!endpoint.latest.empty();
    result.physical=endpoint.physical_buttons;result.generation=endpoint.generation;
    result.poll_us=std::max<uint32_t>(1,endpoint.info->mouse_poll_interval_us);return result;
}

bool take_mouse_report(uint8_t address,usb_raw_transfer_io& io) {
    std::lock_guard<std::mutex> lock(registry_mutex);auto found=endpoints.find(address);
    if(found==endpoints.end())return false;
    auto& endpoint=found->second;
    if(endpoint.inflight)return false;
    uint64_t now=monotonic_ns();expire_front(endpoint,now);
    std::lock_guard<std::mutex> queue_lock(*endpoint.info->data_mutex);auto& physical=*endpoint.info->data_queue;
    bool have_physical=!physical.empty(),have_synthetic=!endpoint.synthetic.empty();
    if(have_synthetic&&endpoint.synthetic.front().guard_activity!=UINT64_MAX&&
       endpoint.synthetic.front().guard_activity!=endpoint.activity)have_synthetic=false;
    if(!have_physical&&!have_synthetic) {
        int x=0,y=0;
        if(!take_idle_guidance(endpoint,now,x,y)||!prepare_standalone(endpoint,io))return false;
        io.mouse_managed=1;io.mouse_generation=endpoint.generation;io.mouse_endpoint_instance=endpoint.instance;
        io.mouse_final_buttons=endpoint.submitted_physical_buttons|endpoint.persistent_buttons|endpoint.scheduled_buttons;
        apply_known_fields(endpoint.profile,io,x,y,0,0,io.mouse_final_buttons);
        return true;
    }

    bool fuse=false,buttons_only=false,standalone=false,competing=false;
    MouseCommand fusion_motion;
    if(have_synthetic&&have_physical) {
        auto& item=endpoint.synthetic.front();const auto& candidate=physical.front();
        bool compatible=candidate.mouse_physical_match&&candidate.mouse_generation==endpoint.generation;
        fusion_motion=item.remaining;
        if(item.kind>=REPORT_TRANSACTION_OUT){
            if(auto part=first_mouse_report(endpoint.profile,item.remaining))fusion_motion=*part;
        }
        fuse=compatible&&motion_fits(endpoint.profile,candidate,fusion_motion);
        buttons_only=compatible&&!item.buttons_committed&&
            (item.persistent!=endpoint.persistent_buttons||item.scheduled!=endpoint.scheduled_buttons||
             item.kind==REPORT_RELEASE_ALL||item.kind>=REPORT_TRANSACTION_OUT);
        if(physical.size()==1&&!fuse&&!buttons_only&&!endpoint.submitted_template.empty()&&
           endpoint.physical_successes_since_standalone>=3)standalone=competing=true;
    } else if(have_synthetic)standalone=true;

    if(!standalone&&have_physical) {
        physical.pop_into(io);endpoint.info->data_cond->notify_all();
        io.mouse_managed=1;io.mouse_physical=1;
        bool compatible=io.mouse_physical_match&&io.mouse_generation==endpoint.generation;
        uint8_t persistent=endpoint.persistent_buttons,scheduled=endpoint.scheduled_buttons;
        MouseCommand applied;
        if(have_synthetic&&compatible&&(fuse||buttons_only)) {
            auto& item=endpoint.synthetic.front();if(fuse)applied=fusion_motion;
            persistent=item.persistent;scheduled=item.scheduled;
            describe_synthetic(endpoint,item,io,applied,true,false,false);
        }
        if(compatible) {
            int x=io.physical_x,y=io.physical_y;
            if(!have_synthetic) {
                if(endpoint.steering)
                    steer_physical(endpoint,io,now,x,y);
                else if(x||y)
                    guide_physical(endpoint,io,now,x,y);
                else if(!io.physical_wheel&&!io.physical_pan)
                    take_idle_guidance(endpoint,now,x,y);
            }
            x+=applied.x;y+=applied.y;
            int wheel=io.physical_wheel+applied.wheel,pan=io.physical_pan+applied.pan;
            io.mouse_final_buttons=io.physical_buttons|persistent|scheduled;
            apply_known_fields(endpoint.profile,io,x,y,wheel,pan,io.mouse_final_buttons);
        }
        return true;
    }

    if(!have_synthetic)return false;
    auto& item=endpoint.synthetic.front();
    if(!prepare_standalone(endpoint,io))return false;
    MouseCommand command=item.remaining;command.buttons=item.persistent|item.scheduled;
    auto part=first_mouse_report(endpoint.profile,command);if(!part)return false;
    MouseCommand applied=*part;endpoint.profile.encode(applied,reinterpret_cast<uint8_t*>(io.data));
    io.mouse_final_buttons=endpoint.submitted_physical_buttons|item.persistent|item.scheduled;
    endpoint.profile.put_buttons(reinterpret_cast<uint8_t*>(io.data),io.mouse_final_buttons);
    describe_synthetic(endpoint,item,io,applied,true,true,competing);return true;
}

void notify_mouse_report_written(uint8_t address,const usb_raw_transfer_io& io,bool success) {
    if(!io.mouse_managed)return;
    WakeScheduler wake{false};
    uint64_t written=monotonic_ns();bool emit=false,finished=false;WriterEvent event;
    {
        std::lock_guard<std::mutex> lock(registry_mutex);auto found=endpoints.find(address);
        if(found==endpoints.end())return;
        auto& endpoint=found->second;if(io.mouse_endpoint_instance!=endpoint.instance)return;
        bool current_layout=io.mouse_generation==endpoint.generation;
        if(!success&&current_layout)++endpoint.writer_failures;
        if(success&&io.mouse_physical) {
            endpoint.physical_successes_since_standalone=std::min<uint8_t>(3,endpoint.physical_successes_since_standalone+1);
            if(io.mouse_physical_match) {
                ++endpoint.physical_submitted;endpoint.submitted_physical_buttons=io.physical_buttons;
                if(current_layout) {
                    usb_raw_transfer_io physical=io;
                    apply_known_fields(endpoint.profile,physical,io.physical_x,io.physical_y,
                                       io.physical_wheel,io.physical_pan,io.physical_buttons);
                    endpoint.submitted_template.assign(reinterpret_cast<const uint8_t*>(physical.data),
                                                       reinterpret_cast<const uint8_t*>(physical.data)+physical.inner.length);
                }
                if(io.physical_queued_ns&&written>=io.physical_queued_ns) {
                    endpoint.residence_ns.push_back(written-io.physical_queued_ns);
                    if(endpoint.residence_ns.size()>MAX_RESIDENCE_SAMPLES)endpoint.residence_ns.pop_front();
                }
            }
        }
        if(success&&io.mouse_competing_standalone)endpoint.physical_successes_since_standalone=0;
        if(current_layout&&io.synthetic_item_id&&endpoint.inflight&&endpoint.inflight_id==io.synthetic_item_id&&
           !endpoint.synthetic.empty()&&endpoint.synthetic.front().id==io.synthetic_item_id) {
            auto& item=endpoint.synthetic.front();
            if(success) {
                if(io.synthetic_apply_buttons) {
                    endpoint.persistent_buttons=io.persistent_buttons;endpoint.scheduled_buttons=io.scheduled_buttons;
                    item.buttons_committed=true;
                }
                item.remaining.x-=io.synthetic_x;item.remaining.y-=io.synthetic_y;
                item.remaining.wheel-=io.synthetic_wheel;item.remaining.pan-=io.synthetic_pan;
                finished=no_motion(item.remaining)&&item.buttons_committed;
            }
            const auto previous_depth=endpoint.synthetic.size();
            endpoint.inflight=false;endpoint.inflight_id=0;if(success)remove_finished_front(endpoint);else update_pending(endpoint);
            wake.changed=endpoint.synthetic.size()<previous_depth;
        }
        if(current_layout&&(io.mouse_report_kind==REPORT_CLICK_PRESS||io.mouse_report_kind==REPORT_CLICK_RELEASE||
           io.mouse_report_kind==REPORT_RELEASE_ALL||io.mouse_report_kind>=REPORT_TRANSACTION_OUT||!success)) {
            event={io.click_session,io.click_command,io.mouse_generation,written,io.click_index,
                   io.mouse_report_kind,io.click_button,io.click_blocked,io.mouse_final_buttons,success};
            event.dx=io.synthetic_x;event.dy=io.synthetic_y;event.finished=finished;emit=true;
        }
    }
    if(emit) {
        wake.changed=true;
        std::lock_guard<std::mutex> lock(event_mutex);
        if(writer_events.size()>=MAX_WRITER_EVENTS)writer_overflow=true;else writer_events.push_back(event);
    }
}

std::vector<WriterEvent> take_writer_events() {
    std::lock_guard<std::mutex> lock(event_mutex);
    std::vector<WriterEvent> result(writer_events.begin(),writer_events.end());writer_events.clear();return result;
}
bool take_writer_overflow() {
    std::lock_guard<std::mutex> lock(event_mutex);bool result=writer_overflow;writer_overflow=false;return result;
}

#ifdef MOUSE_MIXER_TEST_STUBS
void set_mouse_mixer_clock_for_test(uint64_t (*clock_fn)()) {
    std::lock_guard<std::mutex> lock(registry_mutex);test_clock=clock_fn;
}
#endif
